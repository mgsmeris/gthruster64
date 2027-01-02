#include "recorder.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <deque>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "file.h"
#include "privacy.h"
#include "ring.h"
#include "sampler.h"

namespace session
{
namespace
{
constexpr DWORD WorkerPeriodMs = 100, WriteEveryMs = 1000, FlushEveryMs = 2000;
constexpr double SourcesAfterMs = 10000;    // the sources are looked at when a session begins, then after so much time and so much play
constexpr double PartsWaitMs = 500;         // how long a frame waits for its stages, a slow one for its scopes and stacks
// A frame is slow when it takes over SlowFactor times the median of the last MedianFrames frames of play and over SlowMs.
constexpr double SlowFactor = 2, SlowMs = 8, SampleFactor = 1.5, SampleMs = 4;
constexpr size_t MedianFrames = 301, MedianFramesNeeded = 60;
constexpr size_t WholeSlowFrames = 50;      // so many of the worst are kept with everything
// A session's moments are 32-bit counts of 10 us, which end after 11.9 hours, and a file of any size has to be read whole. A stay
// that goes on past either limit is continued in a file of its own.
constexpr double LongestSessionMs = 4 * 3600 * 1000.0;
constexpr uint64_t LargestSessionBytes = 256ull << 20;
constexpr ULONGLONG RangesKeptMs = 60000;   // how long a range of memory is believed to be no module's
constexpr uint32_t NoNumber = 0;

uint32_t Clamp32(double v) { return v <= 0 ? 0 : v >= double(UINT32_MAX) ? UINT32_MAX : uint32_t(v + 0.5); }
uint32_t Since(uint64_t before, uint64_t now) { return now <= before ? 0 : uint32_t((std::min)(now - before, uint64_t(UINT32_MAX))); }

// What the game thread hands over of one frame.
struct GameFrame
{
    uint64_t time;                  // its end
    uint32_t number;
    uint32_t ownTicks;              // the recorder's own work after the frame before
    PlayState state;
    bool interrupted;               // entries before it were lost
    FrameTotals totals;
};
struct SurroundingsAt
{
    uint32_t number;                // the frame it was read after
    uint64_t time;
    uint64_t snapshotTicks;         // the Lua snapshot of that second
    Surroundings s;
};
struct SlowScopes
{
    uint32_t number;
    uint32_t count;
    ScopeTime scopes[MaxScopesOfFrame];
};
struct SlowLua
{
    static constexpr uint32_t MaxRowsOfFrame = 64;
    uint32_t number;
    uint32_t count;
    luacost::Row rows[MaxRowsOfFrame];
};
struct MomentScope
{
    uint64_t moment;
    const char* name;
    uint8_t stage;
};
// The game thread fills it when it is Free, the worker empties it when it is Full.
struct LuaSnapshot
{
    enum State : uint32_t { Free, Full };
    std::atomic<uint32_t> state{ Free };
    uint32_t count, generation;
    uint64_t time;
    luacost::Row rows[luacost::MaxRows];
};

std::string Narrow(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

// What the engine profiler's recording costs per scope on this computer: two time stamps and three words written (vprofrec.h).
double MeasureScopeNs(double ticksPerMs)
{
    constexpr int Rounds = 20000;
    constexpr size_t Words = 4096;
    std::vector<uint64_t> words(Words);
    volatile uint64_t* const ring = words.data();
    const uint64_t start = __rdtsc();
    for (size_t i = 0; i < size_t(Rounds); i++)
    {
        ring[i * 3 % Words] = i;
        ring[(i * 3 + 1) % Words] = __rdtsc();
        ring[(i * 3 + 2) % Words] = __rdtsc();
    }
    return double(__rdtsc() - start) / ticksPerMs * 1e6 / Rounds;
}
}

class Recorder
{
public:
    explicit Recorder(const Settings& settings) : set_(settings), address_(MakeFolder(settings.folder)) {}
    ~Recorder() { Stop(); }
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool Start()
    {
        QueryPerformanceFrequency(&qpcFrequency_);
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        hurry_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!stop_ || !hurry_) return false;
        if (!set_.stackOf) Refuse(Source::Stacks, "nothing can read a thread's stack here");
        else if (!sampler_.Start(set_.stackOf, set_.ticksPerMs)) Refuse(Source::Stacks, "the sampler's thread or timer could not be made");
        worker_ = CreateThread(nullptr, 0, [](void* self) -> DWORD { static_cast<Recorder*>(self)->Work(); return 0; }, this, 0, nullptr);
        return worker_ != nullptr;
    }

    // ---- game thread

    void EndOfFrame(uint32_t number, uint64_t time)
    {
        const uint64_t begun = __rdtsc();
        sampler_.clock.Begin(number + 1, time);
        GameFrame f{};
        f.time = time;
        f.number = number;
        f.ownTicks = game_.ownTicks;
        f.interrupted = game_.interrupted;
        set_.game.totals(f.totals);
        char map[64];
        f.state = set_.game.state(map);
        sampler_.SetThreads(GetCurrentThreadId(), f.totals.renderThread);

        const bool changed = f.state != game_.state || strcmp(map, game_.map) != 0;
        // in the menu and after the file has failed there is no session that Lua rows or a second's figures could go to
        const bool playing = f.state != PlayState::Menu && !failed_.load(std::memory_order_relaxed);
        if (set_.lua.rest && game_.luaRests == playing)
        {
            game_.luaRests = !playing;
            set_.lua.rest(!playing);
        }
        if (set_.lua.endFrame) set_.lua.endFrame();
        if (playing && set_.lua.frameRows && time - game_.time >= slowFrom_.load(std::memory_order_relaxed))
            if (SlowLua* rows = slowLua_.Claim())
            {
                rows->number = number;
                rows->count = set_.lua.frameRows(rows->rows, SlowLua::MaxRowsOfFrame);
                slowLua_.Commit();
            }
        if (playing && (changed || time - game_.secondAt >= uint64_t(set_.ticksPerMs * 1000)))
        {
            game_.secondAt = time;
            const uint64_t snapshotTicks = TakeLuaSnapshot(time);
            if (SurroundingsAt* s = surroundings_.Claim())
            {
                *s = {};
                s->number = number;
                s->time = time;
                s->snapshotTicks = snapshotTicks;
                s->s.state = f.state;
                strcpy_s(s->s.map, map);
                set_.game.surroundings(s->s);
                surroundings_.Commit();
            }
        }
        game_.state = f.state;
        strcpy_s(game_.map, map);
        game_.time = time;
        game_.interrupted = !frames_.Push(f);
        game_.ownTicks = uint32_t(__rdtsc() - begun);
    }

    void Mark() { marks_.Push(__rdtsc()); }

    // ---- the profiler's worker

    void Tree(const StageTimes& times) { stages_.Push(times); }
    uint64_t SlowFrom() const { return slowFrom_.load(std::memory_order_relaxed); }
    void Scopes(uint32_t number, const ScopeTime* scopes, size_t count)
    {
        SlowScopes* s = slowScopes_.Claim();
        if (!s) return;
        s->number = number;
        s->count = uint32_t((std::min)(count, MaxScopesOfFrame));
        std::copy_n(scopes, s->count, s->scopes);
        slowScopes_.Commit();
    }

    uint64_t NextMoment()
    {
        const uint64_t* const next = sampler_.momentTimes.Front();
        if (!next) return ~0ull;
        const uint64_t moment = *next;
        sampler_.momentTimes.Pop();
        return moment;
    }
    void ScopeAt(uint64_t moment, const char* name, uint8_t stage) { momentScopes_.Push({ moment, name, stage }); }

    // ---- any thread

    void Refuse(Source source, const char* reason) { refused_[size_t(source)].store(reason, std::memory_order_release); }
    void SetRenderer(const RenderSource& source)
    {
        renderSource_ = source;
        rendererKnown_.store(true, std::memory_order_release);
    }
    void HurryUp() { if (hurry_) SetEvent(hurry_); }
    uint64_t StoppedTicks() const { return sampler_.gameStoppedTicks.load(std::memory_order_relaxed); }
    bool Recording() const { return recording_.load(std::memory_order_relaxed); }
    bool Failed() const { return failed_.load(std::memory_order_relaxed); }

    void FinishAtExit()
    {
        // The worker was stopped wherever it was. In the middle of a step its containers cannot be trusted; it writes every second.
        if (working_.load(std::memory_order_acquire)) return;
        exiting_ = true;
        Collect(true);
        CloseSession();
    }
    void Stop()
    {
        if (worker_)
        {
            SetEvent(stop_);
            WaitForSingleObject(worker_, INFINITE);
            CloseHandle(worker_);
            worker_ = nullptr;
        }
        sampler_.Stop();
        if (hurry_) CloseHandle(hurry_);
        if (stop_) CloseHandle(stop_);
        hurry_ = stop_ = nullptr;
    }

private:
    static const std::wstring& MakeFolder(const std::wstring& folder)
    {
        CreateDirectoryW(folder.substr(0, folder.size() - 1).c_str(), nullptr);
        return folder;
    }

    uint64_t TakeLuaSnapshot(uint64_t time)
    {
        if (!set_.lua.snapshot || snapshot_->state.load(std::memory_order_acquire) != LuaSnapshot::Free) return 0;
        const uint64_t begun = __rdtsc();
        snapshot_->time = time;
        snapshot_->generation = set_.lua.generation();
        snapshot_->count = set_.lua.snapshot(snapshot_->rows, luacost::MaxRows, true);
        snapshot_->state.store(LuaSnapshot::Full, std::memory_order_release);
        return __rdtsc() - begun;
    }

    // ================================================================ the worker

    // Scopes, stacks and Lua rows of one slow frame arrive on their own; it is written when they are there or late.
    struct SlowFrame
    {
        uint32_t number;
        uint64_t time;
        uint32_t frameTime;
        bool whole;
    };
    struct LuaBefore
    {
        uint64_t calls, inclusive, exclusive, interpreted, bytes;
        uint32_t samples;
    };
    // All that belongs to one file.
    struct Session
    {
        std::string map;
        uint32_t part = 1;                      // of a stay that takes more than one file
        uint64_t start = 0;                     // __rdtsc
        uint64_t frames = 0, slow = 0, framesLost = 0, presentsLost = 0;
        PlayState state = PlayState::Unknown;
        std::unordered_map<std::string, uint32_t> names;
        std::unordered_map<const void*, uint32_t> namesByAddress;       // literals and the Lua recorder's kept strings
        std::unordered_map<std::string, uint32_t> stacks;
        std::unordered_map<uint32_t, uint32_t> luaRows;                 // the Lua recorder's number -> the file's
        uint32_t luaRowCount = 0;
        std::vector<double> worst;              // a heap, the least of the worst first
        uint64_t samplesBefore = 0, samplerBefore = 0, workerBefore = 0, stopsBefore = 0, stoppedBefore = 0;
        std::string addressHash;
        uint64_t came[SourceCount] = {};        // from each source
        double playedMs = 0;
        bool sourcesAfterTime = false, sourcesAfterPlay = false;        // looked at again
        SourceState sources[SourceCount] = {};
    };

    void Work()
    {
        SetThreadDescription(GetCurrentThread(), L"g64 session recorder");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        scopeNs_ = MeasureScopeNs(set_.ticksPerMs);
        const HANDLE waits[] = { stop_, hurry_ };
        for (;;)
        {
            const DWORD woken = WaitForMultipleObjects(2, waits, FALSE, WorkerPeriodMs);
            const uint64_t begun = __rdtsc();
            working_.store(true, std::memory_order_release);
            const bool stopping = woken == WAIT_OBJECT_0, hurried = woken == WAIT_OBJECT_0 + 1;
            if (set_.inFront) unfocused_ = !set_.inFront();
            Collect(stopping);
            const ULONGLONG now = GetTickCount64();
            if (hurried || now - wroteAt_ >= WriteEveryMs)
            {
                wroteAt_ = now;
                LookAtSourcesAgain();
                WriteOut();
            }
            if (hurried || now - flushedAt_ >= FlushEveryMs)
            {
                flushedAt_ = now;
                file_.Flush();
            }
            if (stopping) CloseSession();
            working_.store(false, std::memory_order_release);
            workerTicks_ += __rdtsc() - begun;
            if (stopping) return;
        }
    }

    uint32_t Units(uint64_t ticks) const { return Clamp32(double(ticks) / set_.ticksPerMs * TimeUnitsPerMs); }
    uint32_t NsUnits(uint64_t ns) const { return uint32_t((std::min)(ns / 100, uint64_t(UINT32_MAX))); }
    uint32_t Moment(uint64_t time) const { return time <= s_.start ? 0 : Clamp32(double(time - s_.start) / set_.ticksPerMs * MomentsPerMs); }

    // Takes everything out of the rings. `last`: nothing more will come, so nothing is waited for.
    void Collect(bool last)
    {
        for (; const SlowScopes* scopes = slowScopes_.Front(); slowScopes_.Pop()) scopesOf_.push_back(std::make_unique<SlowScopes>(*scopes));
        for (; const SampledFrame* stacks = sampler_.frames.Front(); sampler_.frames.Pop()) stacksOf_.push_back(std::make_unique<SampledFrame>(*stacks));
        for (; const SlowLua* rows = slowLua_.Front(); slowLua_.Pop()) luaOf_.push_back(std::make_unique<SlowLua>(*rows));

        if (file_.IsOpen()) TakeTheRest();      // before a frame below closes the session it belongs to
        const uint64_t now = __rdtsc();
        bool waiting = false;
        while (const GameFrame* f = frames_.Front())
        {
            while (stages_.Front() && stages_.Front()->number < f->number) stages_.Pop();
            const StageTimes* stages = stages_.Front();
            if (stages && stages->number != f->number) stages = nullptr;
            if (!stages && !last && double(int64_t(now - f->time)) < PartsWaitMs * set_.ticksPerMs) { waiting = true; break; }
            FrameEnded(*f, stages);
            if (stages) stages_.Pop();
            frames_.Pop();
        }
        // A frame that still waits may open a session; what else came with it is left where it is until then.
        if (file_.IsOpen() || !waiting) TakeTheRest();
        WriteSlowFrames(last);
    }
    // What is not tied to a frame's number.
    void TakeTheRest()
    {
        if (rendererKnown_.load(std::memory_order_acquire) && renderSource_.takeFrames) TakePresents();
        for (; const uint64_t* mark = marks_.Front(); marks_.Pop())
            if (file_.IsOpen()) WriteEvent(EventKind::Marker, *mark, "");
        if (snapshot_->state.load(std::memory_order_acquire) == LuaSnapshot::Full)
        {
            LuaSecond(*snapshot_);
            snapshot_->state.store(LuaSnapshot::Free, std::memory_order_release);
        }
        TakeMoments(false);
    }

    // ---- the sources

    void Came(Source source, uint64_t count = 1) { s_.came[size_t(source)] += count; }
    void LookAtSources(bool logAll, bool log)
    {
        Payload p;
        p.Add(Moment(__rdtsc())).Add(uint8_t(SourceCount));
        for (size_t i = 0; i < SourceCount; i++)
        {
            const SourceText& text = TextOf(Source(i));
            const char* const refused = refused_[i].load(std::memory_order_acquire);
            // a source refused later on may have worked until then: what came of it stands beside the reason
            const SourceState state = refused ? SourceState::Refused : s_.came[i] ? SourceState::Working : SourceState::Empty;
            const char* const reason = refused ? refused : s_.came[i] ? "" : text.whyEmpty;
            p.Text(text.name).Text(text.label).Add(uint8_t(state)).Add(uint32_t((std::min)(s_.came[i], uint64_t(UINT32_MAX)))).Text(reason);
            if (log && (logAll || state != s_.sources[i]))
                set_.log("session: source %s: %s%s%s", text.label, NameOf(state), *reason ? ": " : "", !refused && !s_.came[i] && !s_.frames ? "nothing yet" : reason);
            s_.sources[i] = state;
        }
        blocks_.push_back({ BlockType::Sources, std::move(p) });
    }
    void LookAtSourcesAgain()
    {
        if (!file_.IsOpen()) return;
        const bool time = !s_.sourcesAfterTime && double(int64_t(lastFrame_.time - s_.start)) >= SourcesAfterMs * set_.ticksPerMs;
        const bool play = !s_.sourcesAfterPlay && s_.playedMs >= SourcesAfterMs;
        if (!time && !play) return;
        s_.sourcesAfterTime |= time;
        s_.sourcesAfterPlay |= play;
        LookAtSources(time, true);
    }

    // ---- the game thread at moments chosen at random

    void TakeMoments(bool last)
    {
        while (const SampledMoment* m = sampler_.moments.Front())
        {
            const MomentScope* scope = momentScopes_.Front();
            while (scope && scope->moment < m->time) { momentScopes_.Pop(); scope = momentScopes_.Front(); }
            if (scope && scope->moment != m->time) scope = nullptr;
            const bool late = double(int64_t(__rdtsc() - m->time)) > PartsWaitMs * set_.ticksPerMs;
            if (!scope && !late && !last) return;
            if (file_.IsOpen() && m->depth && m->time > s_.start)
            {
                Came(Source::Stacks);
                newMoments_.Add(Moment(m->time)).Add(scope ? scope->stage : UnknownStage).Add(NameAt(scope ? scope->name : nullptr, false)).Add(StackNumber(m->address, m->depth));
            }
            if (scope) momentScopes_.Pop();
            sampler_.moments.Pop();
        }
    }

    void FrameEnded(const GameFrame& f, const StageTimes* stages)
    {
        for (const SurroundingsAt* at = surroundings_.Front(); at && at->number <= f.number; surroundings_.Pop(), at = surroundings_.Front()) SecondPassed(*at);
        if (f.state == PlayState::Menu)
        {
            if (file_.IsOpen()) CloseSession();
        }
        else if (file_.IsOpen() && lastFrame_.time) AddFrame(f, stages);
        lastFrame_ = f;
    }

    void SecondPassed(const SurroundingsAt& at)
    {
        const char* const map = at.s.map;
        if (at.s.state == PlayState::Menu) return;
        const bool full = file_.IsOpen() && (double(int64_t(at.time - s_.start)) >= LongestSessionMs * set_.ticksPerMs || file_.Written() >= LargestSessionBytes);
        // A stay that goes on in a file of its own, on the map it had when the engine names none just now: both files say so.
        const bool goesOn = full && (!*map || s_.map == map);
        const std::string stay = goesOn ? s_.map : std::string();
        const uint32_t part = goesOn ? s_.part + 1 : 1;
        if (goesOn) WriteInfo("next_part=" + std::to_string(part) + "\n");
        if (file_.IsOpen() && ((*map && s_.map != map) || full)) CloseSession();        // another map, or enough for one file: a session of its own
        if (!file_.IsOpen()) OpenSession(goesOn ? stay.c_str() : map, at.time, part);
        if (!file_.IsOpen()) return;
        if (at.s.state != s_.state)
        {
            s_.state = at.s.state;
            WriteEvent(EventKind::State, at.time, s_.state == PlayState::Loading ? "loading" : "playing");
        }
        if (s_.addressHash.empty() && at.s.address[0])
        {
            s_.addressHash = address_.Of(at.s.address);
            if (!s_.addressHash.empty()) WriteInfo("server=" + s_.addressHash + "\n");
        }
        uint32_t* const row = seconds_.Next();
        row[second::Time] = Moment(at.time);
        row[second::TickRate] = at.s.tickRate;
        row[second::Ping] = at.s.pingMs;
        row[second::Players] = at.s.players;
        row[second::MaxPlayers] = at.s.maxPlayers;
        row[second::Entities] = at.s.entities;
        row[second::Npcs] = at.s.npcs;
        row[second::Props] = at.s.props;
        for (size_t axis = 0; axis < 3; axis++) row[second::X + axis] = uint32_t(at.s.place[axis]);
        Came(Source::TickRate, at.s.tickRate != 0);
        Came(Source::EntityCounts, at.s.entities != 0);
        Came(Source::Place, at.s.place[0] || at.s.place[1] || at.s.place[2]);
        row[second::LuaHeapKb] = uint32_t((std::min)(at.s.luaHeapBytes / 1024, uint64_t(UINT32_MAX)));
        const uint64_t framesLost = frames_.Lost(), samples = sampler_.samplesTaken.load(std::memory_order_relaxed),
                       sampler = sampler_.samplerTicks.load(std::memory_order_relaxed), stops = sampler_.gameStops.load(std::memory_order_relaxed),
                       stopped = sampler_.gameStoppedTicks.load(std::memory_order_relaxed);
        row[second::FramesLost] = Since(framesLostBefore_, framesLost);
        row[second::PresentsLost] = Since(s_.presentsLost, presentsLost_);
        row[second::StackSamples] = Since(s_.samplesBefore, samples);
        row[second::Suspended] = Units(sampler - s_.samplerBefore);
        row[second::WorkerTime] = Units(workerTicks_ - s_.workerBefore);
        row[second::Snapshot] = Units(at.snapshotTicks);
        row[second::GameStops] = Since(s_.stopsBefore, stops);
        row[second::GameStopped] = Units(stopped - s_.stoppedBefore);
        row[second::GameLongestStop] = Units(sampler_.TakeLongestStop());
        framesLostBefore_ = framesLost;
        s_.presentsLost = presentsLost_;
        s_.samplesBefore = samples; s_.samplerBefore = sampler; s_.workerBefore = workerTicks_;
        s_.stopsBefore = stops; s_.stoppedBefore = stopped;
        GpuSecond(at.time);
    }

    void AddFrame(const GameFrame& f, const StageTimes* stages)
    {
        const uint64_t ticks = f.time - lastFrame_.time;
        const FrameTotals &now = f.totals, &before = lastFrame_.totals;
        uint32_t* const row = rows_.Next();
        row[frame::Number] = f.number;
        row[frame::End] = Moment(f.time);
        row[frame::Frame] = Units(ticks);
        uint32_t flags = 0;
        if (f.state == PlayState::Loading || lastFrame_.state != f.state) flags |= frame::Loading;
        if (now.menuOpen) flags |= frame::MenuOpen;
        if (unfocused_) flags |= frame::Unfocused;
        if (now.queueKnown) flags |= frame::QueueKnown;
        if (now.queueKnown && !now.renderThread) flags |= frame::PresentsItself;
        if (stages)
        {
            for (size_t s = 0; s < StageCount; s++) row[frame::FirstStage + s] = Units(uint64_t((std::max)(stages->ticks[s], int64_t(0))));
            row[frame::Scopes] = stages->scopes;
            row[frame::LuaCalls] = stages->counted[size_t(Counted::LuaCalls)];
            row[frame::ModelsDrawn] = stages->counted[size_t(Counted::ModelsDrawn)];
            row[frame::PropDraws] = stages->counted[size_t(Counted::PropDraws)];
            row[frame::ParticleDraws] = stages->counted[size_t(Counted::ParticleDraws)];
            row[frame::BoneSetups] = stages->counted[size_t(Counted::BoneSetups)];
            Came(Source::Stages);
        }
        else
        {
            flags |= frame::NoStages;
            const uint64_t render = now.waitedForRender - before.waitedForRender, limiter = now.waitedForLimiter - before.waitedForLimiter;
            if (now.queueKnown && now.limiterKnown) flags |= frame::WaitsKnown;
            row[frame::FirstStage + size_t(Stage::RenderWait)] = Units(render);
            row[frame::FirstStage + size_t(Stage::Limiter)] = Units(limiter);
            row[frame::FirstStage + size_t(Stage::Unnamed)] = Units(ticks > render + limiter ? ticks - render - limiter : 0);
        }
        if (now.limiterKnown) flags |= frame::LimiterSeen;
        row[frame::GcStep] = Units(now.gcStep - before.gcStep);
        row[frame::GcFull] = Units(now.gcFull - before.gcFull);
        row[frame::GcMark] = Units(now.gcMark - before.gcMark);
        row[frame::GcSweep] = Units(now.gcSweep - before.gcSweep);
        row[frame::GcFinalize] = Units(now.gcFinalize - before.gcFinalize);
        row[frame::LuaBytes] = Since(before.luaBytes, now.luaBytes);
        row[frame::FileOps] = Since(before.fileOps, now.fileOps);
        row[frame::FileBytes] = Since(before.fileBytes, now.fileBytes);
        row[frame::FileTime] = Clamp32(double(now.fileTicks - before.fileTicks) * 1000 * TimeUnitsPerMs / double(qpcFrequency_.QuadPart));
        row[frame::NetIn] = Since(before.netIn, now.netIn);
        row[frame::NetOut] = Since(before.netOut, now.netOut);
        row[frame::EntityPackets] = Since(before.entityPackets, now.entityPackets);
        row[frame::EntityUpdates] = Since(before.entityUpdates, now.entityUpdates);
        row[frame::QueueFrame] = uint32_t(now.queueFrames);
        row[frame::Own] = Units(f.ownTicks);
        s_.frames++;
        Came(Source::RenderWait, row[frame::FirstStage + size_t(Stage::RenderWait)] != 0);
        Came(Source::LimiterWait, row[frame::FirstStage + size_t(Stage::Limiter)] != 0);
        Came(Source::Network, row[frame::NetIn]);
        Came(Source::EntityUpdates, row[frame::EntityPackets]);
        Came(Source::LuaMemory, row[frame::LuaBytes]);
        Came(Source::Collector, (row[frame::GcStep] | row[frame::GcFull]) != 0);
        Came(Source::FileReads, row[frame::FileOps]);

        const bool play = !(flags & (frame::Loading | frame::MenuOpen | frame::Unfocused)) && !f.interrupted;
        if (play)
        {
            const double ms = double(ticks) / set_.ticksPerMs;
            s_.playedMs += ms;
            const double median = Median();
            if (median > 0 && ms > SlowMs && ms > SlowFactor * median)
            {
                flags |= frame::Slow;
                slow_.push_back({ f.number, f.time, row[frame::Frame], AmongWorst(ms) });
                s_.slow++;
            }
            recent_[recentCount_++ % MedianFrames] = float(ms);
        }
        row[frame::Flags] = flags;
        SetLimits(play);
    }

    double Median()
    {
        const size_t n = size_t((std::min)(recentCount_, uint64_t(MedianFrames)));
        if (n < MedianFramesNeeded) return 0;
        constexpr uint64_t Every = 16;
        if (recentCount_ - medianAt_ >= Every || median_ <= 0)
        {
            float sorted[MedianFrames];
            std::copy_n(recent_, n, sorted);
            std::nth_element(sorted, sorted + n / 2, sorted + n);
            median_ = sorted[n / 2];
            medianAt_ = recentCount_;
        }
        return median_;
    }
    // What the game thread, the profiler's worker and the sampler go by. While nothing is played nothing is slow.
    void SetLimits(bool play)
    {
        const double median = play ? Median() : 0;
        const auto ticks = [&](double ms) { return uint64_t(ms * set_.ticksPerMs); };
        const uint64_t slow = median > 0 ? ticks((std::max)(SlowMs, SlowFactor * median)) : StackSampler::NoLimit;
        slowFrom_.store(slow, std::memory_order_relaxed);
        sampler_.SetLimits(median > 0 ? ticks((std::max)(SampleMs, SampleFactor * median)) : StackSampler::NoLimit, slow);
    }
    bool AmongWorst(double ms)
    {
        std::vector<double>& w = s_.worst;
        const auto least = std::greater<double>();
        if (w.size() == WholeSlowFrames)
        {
            if (ms <= w.front()) return false;
            std::pop_heap(w.begin(), w.end(), least);
            w.pop_back();
        }
        w.push_back(ms);
        std::push_heap(w.begin(), w.end(), least);
        return true;
    }

    // ---- names, stacks, Lua rows: written when first used

    uint32_t Name(std::string_view text)
    {
        const auto [at, added] = s_.names.try_emplace(std::string(text), uint32_t(s_.names.size() + 1));
        if (added) newNames_.Add(at->second).Text(text);
        return at->second;
    }
    uint32_t NameAt(const char* kept, bool fromLua)
    {
        if (!kept || !*kept) return NoNumber;
        const auto [at, added] = s_.namesByAddress.try_emplace(kept, NoNumber);
        if (added) at->second = fromLua ? Name(WithoutIds(kept)) : Name(kept);
        return at->second;
    }
    uint32_t StackNumber(const uint64_t* address, size_t depth)
    {
        const std::string_view key(reinterpret_cast<const char*>(address), depth * sizeof *address);
        const auto [at, added] = s_.stacks.try_emplace(std::string(key), uint32_t(s_.stacks.size() + 1));
        if (added)
        {
            newStacks_.Add(at->second).Add(uint8_t(depth)).Raw(key);
            for (size_t i = 0; i < depth && !modulesDue_; i++) modulesDue_ = InUnlistedModule(address[i]);
        }
        return at->second;
    }
    uint32_t LuaRowNumber(const luacost::Row& r)
    {
        const auto [at, added] = s_.luaRows.try_emplace(r.id, NoNumber);
        if (added)
        {
            at->second = ++s_.luaRowCount;
            // a place in a module is the recorder's own text: its digits are an address in a file, not somebody's number
            newLuaRows_.Add(at->second).Add(uint8_t(r.kind)).Add(uint8_t(r.realm)).Add(uint8_t(r.counted)).Add(NameAt(r.name, !r.namedByPlace)).Add(NameAt(r.source, true)).Add(r.line);
        }
        return at->second;
    }

    // ---- modules, so that addresses can be named after the game has ended

    struct Module { uint64_t base; uint32_t size; };
    bool InKnownModule(uint64_t address) const
    {
        const auto after = std::upper_bound(modules_.begin(), modules_.end(), address, [](uint64_t a, const Module& m) { return a < m.base; });
        return after != modules_.begin() && address - std::prev(after)->base < std::prev(after)->size;
    }
    // Whether `address` is code of a module the list does not have yet. Code made at run time (Lua's compiled traces) is in no
    // module however often they are listed, so the piece of memory such an address lies in is kept and asked about once. Not for
    // ever: memory that was given back may hold a module later.
    bool InUnlistedModule(uint64_t address)
    {
        if (InKnownModule(address)) return false;
        const ULONGLONG now = GetTickCount64();
        if (now - rangesAt_ >= RangesKeptMs)
        {
            notModules_.clear();
            rangesAt_ = now;
        }
        for (const Module& range : notModules_) if (address - range.base < range.size) return false;
        MEMORY_BASIC_INFORMATION memory{};
        if (!VirtualQuery(reinterpret_cast<const void*>(address), &memory, sizeof memory)) return false;
        if (memory.Type == MEM_IMAGE) return true;
        const auto base = reinterpret_cast<uint64_t>(memory.BaseAddress);
        if (memory.State != MEM_FREE) notModules_.push_back({ base, uint32_t((std::min)(uint64_t(memory.RegionSize), uint64_t(UINT32_MAX))) });
        return false;
    }
    // Inside the game's folder the path from there; a Windows DLL as "windows\..."; any other only its name: a path can hold the user's.
    std::string ModulePath(const std::wstring& path) const
    {
        wchar_t windows[MAX_PATH] = L"";
        GetWindowsDirectoryW(windows, MAX_PATH);
        const size_t root = set_.gameRoot.size(), windowsLength = wcslen(windows);
        if (root && !_wcsnicmp(path.c_str(), set_.gameRoot.c_str(), root)) return Narrow(path.substr(root));
        if (windowsLength && !_wcsnicmp(path.c_str(), windows, windowsLength)) return "windows" + Narrow(path.substr(windowsLength));
        return Narrow(path.substr(path.find_last_of(L'\\') + 1));
    }
    void ListModules(Payload& out)
    {
        constexpr ULONGLONG AtMostEveryMs = 5000;       // code made at run time (Lua's) is in no module, however often one looks
        const ULONGLONG now = GetTickCount64();
        if (exiting_ || !modulesDue_ || (modulesAt_ && now - modulesAt_ < AtMostEveryMs)) return;
        modulesDue_ = false;
        modulesAt_ = now;
        const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
        if (all == INVALID_HANDLE_VALUE) return;
        MODULEENTRY32W m{ sizeof m };
        modules_.clear();
        for (BOOL more = Module32FirstW(all, &m); more; more = Module32NextW(all, &m))
        {
            const auto base = reinterpret_cast<uint64_t>(m.modBaseAddr);
            modules_.push_back({ base, m.modBaseSize });
            out.Add(base).Add(uint32_t(m.modBaseSize)).Add(TimestampOf(m.modBaseAddr)).Text(ModulePath(m.szExePath));
        }
        CloseHandle(all);
        std::sort(modules_.begin(), modules_.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
    }
    // Of a module's image in memory; 0 when it was unloaded since it was listed.
    static uint32_t TimestampOf(const BYTE* base)
    {
        __try
        {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
            return reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew)->FileHeader.TimeDateStamp;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    // ---- slow frames

    template <typename T> static const T* Of(const std::vector<std::unique_ptr<T>>& parts, uint32_t number)
    {
        for (const std::unique_ptr<T>& p : parts) if (p->number == number) return p.get();
        return nullptr;
    }
    template <typename T> static void Forget(std::vector<std::unique_ptr<T>>& parts, uint32_t before)
    {
        std::erase_if(parts, [before](const std::unique_ptr<T>& p) { return p->number < before; });
    }
    void WriteSlowFrames(bool last)
    {
        const uint64_t now = __rdtsc();
        while (!slow_.empty())
        {
            const SlowFrame& f = slow_.front();
            const SlowScopes* const scopes = Of(scopesOf_, f.number);
            const SampledFrame* const stacks = Of(stacksOf_, f.number);
            const bool late = double(int64_t(now - f.time)) > PartsWaitMs * set_.ticksPerMs;
            if (!last && !late && !(scopes && (stacks || !set_.stackOf))) break;
            Payload p;
            DescribeSlowFrame(p, f, scopes, stacks, Of(luaOf_, f.number));
            blocks_.push_back({ BlockType::SlowFrame, std::move(p) });
            if (stacks)
            {
                const GameThreadSeen& game = stacks->game;
                Payload seen;
                seen.Add(GameThreadCells{ f.number, game.stops, Units(game.stoppedTicks), Units(game.longestStop), Units(game.watchedTicks), Units(game.ranTicks) });
                blocks_.push_back({ BlockType::GameThread, std::move(seen) });
            }
            slow_.pop_front();
        }
        // A part can come before its frame is looked at, so what belongs to frames yet to come stays.
        const uint32_t keepFrom = slow_.empty() ? lastFrame_.number + 1 : slow_.front().number;
        Forget(scopesOf_, keepFrom);
        Forget(stacksOf_, keepFrom);
        Forget(luaOf_, keepFrom);
    }
    void DescribeSlowFrame(Payload& p, const SlowFrame& f, const SlowScopes* scopes, const SampledFrame* stacks, const SlowLua* lua)
    {
        // of frames that are not among the worst, what is needed to tell what they were slow from
        const double leastShare = f.whole ? 0.001 : 0.03;
        const size_t mostStacks = f.whole ? SampledFrame::StacksPerKind : 2;
        const uint32_t mostLuaRows = f.whole ? SlowLua::MaxRowsOfFrame : 8;

        std::vector<int16_t> placeOf;
        std::vector<ScopeCells> kept;
        if (scopes)
        {
            placeOf.assign(scopes->count, int16_t(-1));
            for (uint32_t i = 0; i < scopes->count; i++)
            {
                const ScopeTime& s = scopes->scopes[i];
                const uint32_t time = Units(s.ticks);
                const int16_t parent = s.parent < 0 ? int16_t(-1) : placeOf[size_t(s.parent)];
                if (time < leastShare * f.frameTime || (s.parent >= 0 && parent < 0)) continue;
                placeOf[i] = int16_t(kept.size());
                kept.push_back({ parent, uint8_t(s.stage), NameAt(s.name, false), s.calls, time });
            }
        }
        std::vector<ThreadCells> threads;
        std::vector<std::vector<const SampledStack*>> stacksOf;
        if (stacks)
            for (size_t k = 0; k < size_t(ThreadKind::Count); k++)
            {
                if (!stacks->samples[k]) continue;
                std::vector<const SampledStack*> of;
                for (uint32_t i = 0; i < stacks->stacks && of.size() < mostStacks; i++)
                    if (size_t(stacks->stack[i].kind) == k) of.push_back(&stacks->stack[i]);
                threads.push_back({ uint8_t(k), stacks->samples[k], uint16_t(of.size()) });
                stacksOf.push_back(std::move(of));
            }
        const uint32_t luaRows = lua ? (std::min)(lua->count, mostLuaRows) : 0;

        p.Add(SlowFrameHeader{ f.number, f.frameTime, stacks ? Units(stacks->samplerTicks) : 0, uint8_t(f.whole), uint16_t(kept.size()), uint16_t(threads.size()),
                               uint16_t(luaRows) });
        for (const ScopeCells& s : kept) p.Add(s);
        for (size_t t = 0; t < threads.size(); t++)
        {
            p.Add(threads[t]);
            for (const SampledStack* s : stacksOf[t]) p.Add(StackNumber(s->address, s->depth)).Add(s->samples);
        }
        for (uint32_t i = 0; i < luaRows; i++)
        {
            const luacost::Row& r = lua->rows[i];
            p.Add(LuaRowNumber(r)).Add(CellsOf(r, {}));
        }
    }

    // ---- Lua

    LuaCells CellsOf(const luacost::Row& r, const LuaBefore& b) const
    {
        // The clock's rate is measured anew for every snapshot, so a total that stood still may come out a little lower than before.
        const auto grown = [this](uint64_t before, uint64_t now) { return now > before ? NsUnits(now - before) : 0; };
        return { Since(b.calls, r.calls), grown(b.inclusive, r.inclusiveNs), grown(b.exclusive, r.exclusiveNs), NsUnits(r.worstNs),
                 grown(b.interpreted, r.interpretedNs), Since(b.samples, r.samples), Since(b.bytes, r.allocBytes) };
    }
    void LuaSecond(const LuaSnapshot& snapshot)
    {
        if (snapshot.generation != luaGeneration_)
        {
            luaGeneration_ = snapshot.generation;
            luaBefore_.assign(luacost::MaxRows, LuaBefore{});
            s_.luaRows.clear();     // the numbers may stand for others now
        }
        constexpr size_t MostRows = 400;        // by their own time; the rest of a kind and realm is one row
        struct Changed { const luacost::Row* row; LuaCells cells; };
        std::vector<Changed> changed;
        for (uint32_t i = 0; i < snapshot.count; i++)
        {
            const luacost::Row& r = snapshot.rows[i];
            if (r.id >= luacost::MaxRows) continue;
            LuaBefore& b = luaBefore_[r.id];
            const LuaCells cells = CellsOf(r, b);
            b = { r.calls, (std::max)(b.inclusive, r.inclusiveNs), (std::max)(b.exclusive, r.exclusiveNs), (std::max)(b.interpreted, r.interpretedNs), r.allocBytes, r.samples };
            if (cells.calls || cells.inclusive || cells.bytes) changed.push_back({ &r, cells });
        }
        // what a snapshot from the session's start holds was done before the session: the next one is compared with it
        if (!file_.IsOpen() || snapshot.time <= s_.start || changed.empty()) return;
        Came(Source::LuaRows, changed.size());
        std::sort(changed.begin(), changed.end(), [](const Changed& a, const Changed& b) { return a.cells.exclusive > b.cells.exclusive; });

        std::vector<std::pair<uint32_t, LuaCells>> rows;
        for (size_t i = 0; i < changed.size(); i++)
        {
            const Changed& c = changed[i];
            if (i < MostRows) { rows.push_back({ LuaRowNumber(*c.row), c.cells }); continue; }
            const uint32_t rest = RestRow(c.row->kind, c.row->realm);
            auto at = std::find_if(rows.begin() + MostRows, rows.end(), [rest](const auto& r) { return r.first == rest; });
            if (at == rows.end()) at = rows.insert(rows.end(), { rest, LuaCells{} });
            at->second.calls += c.cells.calls;
            at->second.exclusive += c.cells.exclusive;
            at->second.interpreted += c.cells.interpreted;
            at->second.samples += c.cells.samples;
            at->second.bytes += c.cells.bytes;
            at->second.worst = (std::max)(at->second.worst, c.cells.worst);
        }
        Payload p;
        p.Add(Moment(snapshot.time)).Add(uint32_t(rows.size()));
        for (const auto& [row, cells] : rows) p.Add(row).Add(cells);
        blocks_.push_back({ BlockType::LuaSecond, std::move(p) });
    }
    uint32_t RestRow(luacost::Kind kind, luacost::Realm realm)
    {
        luacost::Row rest{};
        rest.name = "(all others)";
        rest.source = "";
        rest.id = luacost::MaxRows + uint32_t(kind) * uint32_t(luacost::Realm::Count) + uint32_t(realm);
        rest.kind = kind;
        rest.realm = realm;
        return LuaRowNumber(rest);
    }

    // ---- the renderer

    void TakePresents()
    {
        G64PresentRecord taken[256];
        uint32_t count;
        do
        {
            count = renderSource_.takeFrames(taken, uint32_t(std::size(taken)), &presentsLost_);
            if (!file_.IsOpen()) continue;
            for (uint32_t i = 0; i < count; i++)
            {
                const G64PresentRecord& r = taken[i];
                if (r.end <= s_.start) continue;
                Came(Source::Presents);
                Came(Source::GpuTime, r.gpuNs != 0);
                uint32_t* const row = presents_.Next();
                row[present::End] = Moment(r.end);
                row[present::QueueFrame] = uint32_t(r.queueFrame);
                row[present::Number] = uint32_t(r.present);
                row[present::GpuPresent] = uint32_t(r.gpuPresent);
                const auto times = { std::pair(present::Gpu, r.gpuNs), { present::Wall, r.wallNs }, { present::Starved, r.starvedNs }, { present::SlotWait, r.slotWaitNs },
                                     { present::GpuWait, r.gpuWaitNs }, { present::SwapWait, r.swapWaitNs }, { present::SwapCall, r.swapCallNs }, { present::Draw, r.drawNs },
                                     { present::Commit, r.commitNs }, { present::Pass, r.passNs }, { present::Textures, r.texturesNs }, { present::Record, r.recordNs },
                                     { present::Pipelines, r.pipelinesNs }, { present::PresentTime, r.presentNs }, { present::Own, r.ownNs },
                                     { present::GenerationGpu, r.generationGpuNs } };
                for (const auto& [cell, ns] : times) row[cell] = NsUnits(ns);
                const auto counts = { std::pair(present::Draws, r.draws), { present::DrawCalls, r.drawCalls }, { present::Passes, r.passes }, { present::Skipped, r.skipped },
                                      { present::Waiting, r.waiting }, { present::PipelinesMade, r.pipelinesMade }, { present::ShadersCompiled, r.shadersCompiled },
                                      { present::ShadersLoaded, r.shadersLoaded }, { present::Uploads, r.uploads }, { present::UploadBytes, r.uploadBytes },
                                      { present::ConstantBytes, r.constantBytes }, { present::Submits, r.submits }, { present::Threaded, r.threaded },
                                      { present::Generated, r.generated } };
                for (const auto& [cell, value] : counts) row[cell] = value;
            }
        } while (count == std::size(taken));
    }
    void GpuSecond(uint64_t time)
    {
        G64GpuPasses now;
        if (!rendererKnown_.load(std::memory_order_acquire) || !renderSource_.gpuPasses || !renderSource_.gpuPasses(&now)) return;
        const uint32_t frames = Since(gpuBefore_.frames, now.frames);
        if (frames && gpuBefore_.count == now.count)
        {
            Payload p;
            p.Add(Moment(time)).Add(frames).Add(uint16_t(now.count));
            for (uint32_t i = 0; i < now.count; i++)
                p.Add(NameAt(now.names[i], false)).Add(Clamp32((now.ms[i] - gpuBefore_.ms[i]) / frames * TimeUnitsPerMs));
            blocks_.push_back({ BlockType::GpuPasses, std::move(p) });
            Came(Source::GpuPasses);
        }
        gpuBefore_ = now;
    }

    // ---- the file

    void WriteInfo(const std::string& lines)
    {
        Payload p;
        p.Raw(lines);
        blocks_.push_back({ BlockType::Info, std::move(p) });
    }
    void WriteEvent(EventKind kind, uint64_t time, const char* text)
    {
        Payload p;
        p.Add(Moment(time)).Add(uint8_t(kind)).Text(text);
        blocks_.push_back({ BlockType::Event, std::move(p) });
    }
    template <typename ColumnOf> void WriteColumns(Table table, size_t count, ColumnOf columnOf)
    {
        Payload p;
        p.Add(uint8_t(table)).Add(uint16_t(count));
        for (size_t c = 0; c < count; c++) p.Text(columnOf(c).name).Add(uint8_t(columnOf(c).unit));
        file_.Write(BlockType::Columns, p, !exiting_);
    }

    // `part`: which file of a stay this is; over 1 when the file before it was closed for its length or size.
    void OpenSession(const char* map, uint64_t time, uint32_t part)
    {
        if (Failed()) return;
        LimitFolder(set_.folder, set_.folderLimit);
        std::string safe = *map ? map : "unknown";
        for (char& c : safe) if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') c = '_';
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t name[128];
        swprintf_s(name, L"%04d%02d%02d-%02d%02d%02d-%.60hs", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, safe.c_str());
        std::wstring path = set_.folder + name + FileExtension;
        for (int copy = 2; !file_.Open(path); copy++)       // two within a second
        {
            constexpr int MostCopies = 9;
            if (GetLastError() == ERROR_FILE_EXISTS && copy <= MostCopies) { path = set_.folder + name + L"-" + std::to_wstring(copy) + FileExtension; continue; }
            set_.log("session: no file could be made in the sessions folder (error %lu); this start of the game is not recorded", GetLastError());
            failed_.store(true, std::memory_order_relaxed);
            return;
        }
        s_ = {};
        s_.map = map;
        s_.part = part;
        s_.start = time;
        s_.presentsLost = presentsLost_;
        s_.samplesBefore = sampler_.samplesTaken.load(std::memory_order_relaxed);
        s_.samplerBefore = sampler_.samplerTicks.load(std::memory_order_relaxed);
        s_.stopsBefore = sampler_.gameStops.load(std::memory_order_relaxed);
        s_.stoppedBefore = sampler_.gameStoppedTicks.load(std::memory_order_relaxed);
        sampler_.TakeLongestStop();
        s_.workerBefore = workerTicks_;
        modulesDue_ = true;
        modulesAt_ = 0;
        recentCount_ = 0;
        median_ = 0;
        for (Payload* p : { &newNames_, &newStacks_, &newLuaRows_, &newMoments_ }) p->Clear();
        blocks_.clear();
        slow_.clear();
        // nothing comes from these two until a key is pressed or a menu opened: they work unless they were refused
        Came(Source::MarkerKey);
        Came(Source::MenuState);
        WriteColumns(Table::Frames, frame::Cells, FrameColumn);
        WriteColumns(Table::Presents, present::Cells, PresentColumn);
        WriteColumns(Table::Seconds, second::Cells, SecondColumn);
        char own[160];
        snprintf(own, sizeof own, "scope_ns=%.1f\nslow_factor=%.1f\nslow_ms=%.0f\n", scopeNs_, SlowFactor, SlowMs);
        WriteInfo(set_.info + "map=" + safe + "\n" + own + (part > 1 ? "part=" + std::to_string(part) + "\n" : std::string()));
        recording_.store(true, std::memory_order_relaxed);
        set_.log("session: recording to sessions\\%s", Narrow(path.substr(set_.folder.size())).c_str());
        LookAtSources(true, true);
    }

    // Definitions first, then what refers to them.
    void WriteOut()
    {
        if (!file_.IsOpen()) return;
        Payload modules;
        ListModules(modules);
        const auto write = [&](BlockType type, Payload& p)
        {
            if (!p.Empty()) file_.Write(type, p, !exiting_);
            p.Clear();
        };
        write(BlockType::Modules, modules);
        write(BlockType::Names, newNames_);
        write(BlockType::Stacks, newStacks_);
        write(BlockType::LuaRows, newLuaRows_);
        write(BlockType::Moments, newMoments_);
        const std::pair<Table, RowBuffer*> tables[] = { { Table::Frames, &rows_ }, { Table::Presents, &presents_ }, { Table::Seconds, &seconds_ } };
        for (const auto& [table, rows] : tables)
        {
            if (!rows->Rows()) continue;
            Payload p;
            rows->WriteTo(p, table);
            file_.Write(BlockType::Rows, p, !exiting_);
            rows->Clear();
        }
        for (const Block& b : blocks_) file_.Write(b.type, b.payload, !exiting_);
        blocks_.clear();
        if (file_.Failed() && !Failed())
        {
            failed_.store(true, std::memory_order_relaxed);
            set_.log("session: the file could not be written further (disk full?); this start of the game is not recorded any more");
            file_.Close();
            recording_.store(false, std::memory_order_relaxed);
            SetLimits(false);
        }
    }

    void CloseSession()
    {
        if (!file_.IsOpen()) return;
        WriteSlowFrames(true);
        TakeMoments(true);
        LookAtSources(false, false);
        WriteOut();
        file_.Write(BlockType::End, Payload(), false);
        file_.Flush();
        const uint64_t written = file_.Written();
        file_.Close();
        recording_.store(false, std::memory_order_relaxed);
        SetLimits(false);
        set_.log("session: %llu frames recorded, %llu of them slow, %.1f MB", static_cast<unsigned long long>(s_.frames), static_cast<unsigned long long>(s_.slow),
                 double(written) / 1048576.0);
    }

    struct Block { BlockType type; Payload payload; };

    const Settings set_;
    const AddressHash address_;
    LARGE_INTEGER qpcFrequency_{};
    HANDLE stop_ = nullptr, hurry_ = nullptr, worker_ = nullptr;
    StackSampler sampler_;

    // The game thread's own.
    struct GameThread
    {
        PlayState state = PlayState::Unknown;
        char map[64] = "";
        uint64_t time = 0, secondAt = 0;
        uint32_t ownTicks = 0;
        bool interrupted = false;
        bool luaRests = false;          // what the Lua recorder was last told
    } game_;

    // Between the threads.
    std::atomic<uint64_t> slowFrom_{ StackSampler::NoLimit };
    std::atomic<bool> recording_{ false }, working_{ false }, rendererKnown_{ false };
    std::atomic<bool> failed_{ false };                                 // no file could be made, or the open one not written: for good
    RenderSource renderSource_{};                                       // written before rendererKnown_
    Ring<GameFrame, 4096> frames_;
    Ring<StageTimes, 4096> stages_;
    Ring<SurroundingsAt, 16> surroundings_;
    Ring<SlowScopes, 16> slowScopes_;
    Ring<SlowLua, 16> slowLua_;
    Ring<uint64_t, 64> marks_;
    Ring<MomentScope, 256> momentScopes_;
    std::atomic<const char*> refused_[SourceCount] = {};
    const std::unique_ptr<LuaSnapshot> snapshot_ = std::make_unique<LuaSnapshot>();

    // The worker's own.
    double scopeNs_ = 0;
    ULONGLONG wroteAt_ = 0, flushedAt_ = 0, modulesAt_ = 0, rangesAt_ = 0;
    uint64_t workerTicks_ = 0, framesLostBefore_ = 0, presentsLost_ = 0;
    bool unfocused_ = false, exiting_ = false, modulesDue_ = false;
    GameFrame lastFrame_{};
    std::deque<SlowFrame> slow_;
    std::vector<std::unique_ptr<SlowScopes>> scopesOf_;
    std::vector<std::unique_ptr<SampledFrame>> stacksOf_;
    std::vector<std::unique_ptr<SlowLua>> luaOf_;
    float recent_[MedianFrames] = {};
    uint64_t recentCount_ = 0, medianAt_ = 0;
    double median_ = 0;
    std::vector<LuaBefore> luaBefore_ = std::vector<LuaBefore>(luacost::MaxRows);      // what each row had at the snapshot before, with or without a file
    uint32_t luaGeneration_ = 0;
    G64GpuPasses gpuBefore_{};
    std::vector<Module> modules_;
    std::vector<Module> notModules_;                                    // pieces of memory found to be no module's (InUnlistedModule)
    Session s_;
    SessionFile file_;
    RowBuffer rows_{ frame::Cells }, presents_{ present::Cells }, seconds_{ second::Cells };
    Payload newNames_, newStacks_, newLuaRows_, newMoments_;
    std::vector<Block> blocks_;
};

void DeleteRecorder::operator()(Recorder* r) const { delete r; }

RecorderPtr StartRecorder(const Settings& settings)
{
    RecorderPtr r(new Recorder(settings));
    return r->Start() ? std::move(r) : nullptr;
}
void EndOfFrame(Recorder& r, uint32_t number, uint64_t time) { r.EndOfFrame(number, time); }
void TreeOfFrame(Recorder& r, const StageTimes& times) { r.Tree(times); }
uint64_t SlowFromTicks(const Recorder& r) { return r.SlowFrom(); }
void ScopesOfFrame(Recorder& r, uint32_t number, const ScopeTime* scopes, size_t count) { r.Scopes(number, scopes, count); }
void Refuse(Recorder& r, Source source, const char* reason) { r.Refuse(source, reason); }
uint64_t NextMoment(Recorder& r) { return r.NextMoment(); }
void ScopeAt(Recorder& r, uint64_t moment, const char* name, uint8_t stage) { r.ScopeAt(moment, name, stage); }
void SetRenderer(Recorder& r, const RenderSource& source) { r.SetRenderer(source); }
void Mark(Recorder& r) { r.Mark(); }
void HurryUp(Recorder& r) { r.HurryUp(); }
uint64_t StoppedTicks(const Recorder& r) { return r.StoppedTicks(); }
bool Recording(const Recorder& r) { return r.Recording(); }
bool Failed(const Recorder& r) { return r.Failed(); }
void FinishAtExit(Recorder& r) { r.FinishAtExit(); }
}
