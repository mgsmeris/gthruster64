using System.Diagnostics;
using System.Runtime.InteropServices;

namespace GThruster64;

/// <summary>
/// gthruster64 selftest-telemetry: the telemetry reader, the benchmark statistics and compare,
/// against the test writer; no game needed. Ends with PASS or FAIL (exit code 0 / 1).
/// </summary>
static class SelfTest
{
    static int fails;

    static void Check(bool ok, string what, string detail = "")
    {
        Console.WriteLine($"  {(ok ? "PASS" : "FAIL")}  {what}{(detail.Length > 0 ? ": " + detail : "")}");
        if (!ok) fails++;
    }

    static bool Near(double a, double b, double eps = 1e-3) => Math.Abs(a - b) <= eps;

    static TmFrame Synth(long i) => new()
    {
        QpcEnd = 1000 + i * 100, FrameMs = i % 1000, GameMs = i % 997, DrawMs = 1.5f, RecordMs = 0.5f,
        Draws = (uint)i, ShadersCompiled = (uint)(i % 3), ConstantKB = (uint)(i * 7),
    };
    static bool Consistent(TmFrame f) => f.FrameMs == f.Seq % 1000 && f.GameMs == f.Seq % 997 && f.Draws == (uint)f.Seq && f.ConstantKB == (uint)(f.Seq * 7);

    public static unsafe int Run()
    {
        fails = 0;
        // fake pids: names that cannot belong to a running game
        int pid = 900000000 + Environment.ProcessId % 1000000;

        // ---- layout: the same sizes and offsets as telemetry.h (MSVC x64)
        Check(sizeof(TmHeader) == 280 && sizeof(TmFrame) == 96 && sizeof(TmEvent) == 128 && Tm.BlockSize == 1048856,
            "struct sizes match telemetry.h", $"header {sizeof(TmHeader)}, frame {sizeof(TmFrame)}, event {sizeof(TmEvent)}, block {Tm.BlockSize}");
        Check(Marshal.OffsetOf<TmHeader>("QpcFrequency") == 16 && Marshal.OffsetOf<TmHeader>("Renderer") == 24 &&
              Marshal.OffsetOf<TmHeader>("ModuleVersion") == 40 && Marshal.OffsetOf<TmHeader>("GameBuild") == 56 &&
              Marshal.OffsetOf<TmHeader>("Map") == 88 && Marshal.OffsetOf<TmHeader>("FrameCount") == 152 &&
              Marshal.OffsetOf<TmHeader>("EventCount") == 160 && Marshal.OffsetOf<TmHeader>("ShadersCompiling") == 168 &&
              Marshal.OffsetOf<TmHeader>("CompilingNow") == 184 &&
              Marshal.OffsetOf<TmFrame>("FrameMs") == 16 && Marshal.OffsetOf<TmFrame>("Draws") == 52 && Marshal.OffsetOf<TmFrame>("ConstantKB") == 76 &&
              Marshal.OffsetOf<TmEvent>("Kind") == 16 && Marshal.OffsetOf<TmEvent>("Ms") == 20 && Marshal.OffsetOf<TmEvent>("A") == 24 &&
              Marshal.OffsetOf<TmEvent>("Name") == 32 && Tm.EventsOffset == 786712,
            "field offsets match telemetry.h");

        // ---- no block, and a block that is not ready
        Check(TelemetryReader.Open(pid, out var why0) == null && why0 != null, "no block: no reader", why0);

        using (var w = new TelemetryWriter(pid, Tm.RendererD3D12, "1.2.3", "build-x", "gm_flatgrass", Tm.FlagSafeMode | Tm.FlagRenderThread))
        {
            // ---- round trip: header, live state, frames, events
            using var r = TelemetryReader.Open(pid, out var why);
            Check(r != null, "the reader opens the block", why ?? "");
            if (r == null) return Finish();
            var st = r.State();
            Check(st.Renderer == Tm.RendererD3D12 && st.ModuleVersion == "1.2.3" && st.GameBuild == "build-x" && st.Map == "gm_flatgrass" && st.SafeMode && st.ProcessId == (uint)pid,
                "header round trip", $"{st.ModuleVersion} {st.GameBuild} {st.Map}");
            w.SetLive(3, 9, 1500, 220, "water_ps30");
            st = r.State();
            Check(st.ShadersCompiling == 3 && st.ShadersQueued == 9 && st.ShadersTotal == 1500 && st.PipelinesTotal == 220 && st.CompilingNow == "water_ps30",
                "live state round trip");

            for (long i = 0; i < 100; i++) w.WriteFrame(Synth(i));
            for (int i = 0; i < 10; i++) w.WriteEvent(Tm.EventShaderCompiled, i * 1.5f, i, -i, $"shader_{i}_ps30", 5000 + i);
            w.WriteEvent(Tm.EventMarker, 0, 0, 0, new string('x', 200));
            var frames = new List<TmFrame>();
            var events = new List<TmEvent>();
            r.ReadFrames(frames); r.ReadEvents(events);
            bool same = frames.Count == 100;
            for (int i = 0; same && i < 100; i++)
            {
                var a = frames[i]; var b = Synth(i);
                same = a.Seq == i && a.QpcEnd == b.QpcEnd && a.FrameMs == b.FrameMs && a.GameMs == b.GameMs && a.DrawMs == b.DrawMs &&
                       a.RecordMs == b.RecordMs && a.Draws == b.Draws && a.ShadersCompiled == b.ShadersCompiled && a.ConstantKB == b.ConstantKB;
            }
            Check(same, "100 frames round trip", $"{frames.Count} read");
            bool evOk = events.Count == 11;
            for (int i = 0; evOk && i < 10; i++)
                evOk = events[i].Seq == i && events[i].Kind == Tm.EventShaderCompiled && events[i].Ms == i * 1.5f && events[i].A == i &&
                       events[i].B == -i && events[i].NameText == $"shader_{i}_ps30" && events[i].Qpc == 5000 + i;
            Check(evOk && events[10].NameText == new string('x', 95), "11 events round trip; a long name is cut at 95 chars");
            frames.Clear(); events.Clear();
            Check(r.ReadFrames(frames) == 0 && r.ReadEvents(events) == 0, "nothing new: nothing returned");

            // ---- ring wraparound: the reader fell behind by more than the ring
            for (long i = 100; i < 100 + Tm.FrameCapacity + 500; i++) w.WriteFrame(Synth(i));
            r.ReadFrames(frames);
            long end = 100 + Tm.FrameCapacity + 500;
            // the oldest record's slot is the one the writer fills next, so it is never trusted
            bool contiguous = frames.Count == Tm.FrameCapacity - 1 && frames[0].Seq == end - Tm.FrameCapacity + 1 && frames[^1].Seq == end - 1;
            for (int i = 1; contiguous && i < frames.Count; i++) contiguous = frames[i].Seq == frames[i - 1].Seq + 1 && Consistent(frames[i]);
            Check(contiguous && r.FramesLost == 500 && r.FramesTorn == 1, "wraparound: the newest 8191 frames in order; 500 lost, the oldest (slot being reused) dropped",
                $"{frames.Count} read, lost {r.FramesLost}, dropped {r.FramesTorn}");
            frames.Clear();
            for (long i = end; i < end + 10; i++) w.WriteFrame(Synth(i));
            r.ReadFrames(frames);
            Check(frames.Count == 10 && frames[0].Seq == end && frames[9].Seq == end + 9, "after wraparound: new frames from the right slots");
            end += 10;

            // ---- torn records
            // 1. the writer is part way through frame `end`, whose slot holds the oldest record
            //    (end - capacity): the fields are new, the sequence number and the counter not
            //    yet. By its sequence number the copy looks valid; the counter shows the slot is
            //    being reused, so it is dropped.
            frames.Clear();
            using (var r1 = TelemetryReader.Open(pid, out _))
            {
                w.BeginFrameWithoutCommit(end, Synth(end));
                r1.NextFrame = end - Tm.FrameCapacity;
                r1.ReadFrames(frames);
                Check(frames.Count == Tm.FrameCapacity - 1 && frames.All(f => f.Seq != end - Tm.FrameCapacity) && frames.All(Consistent) && r1.FramesTorn == 1,
                    "a slot the writer is rewriting is dropped (sequence number unchanged, counter reached it)",
                    $"read {frames.Count}, torn {r1.FramesTorn}");
            }
            w.SetFrameSeq(end, end);      // the writer finishes frame `end`
            w.SetFrameCount(end + 1);
            end += 1;

            // 2. a slot whose sequence number is not its index (overwritten before the copy)
            frames.Clear();
            long idx = end - 3;
            w.SetFrameSeq(idx, idx + 12345);
            var r2 = TelemetryReader.Open(pid, out _);
            r2.NextFrame = end - 5;
            r2.ReadFrames(frames);
            Check(frames.Count == 4 && frames.All(f => f.Seq != idx) && frames.All(Consistent), "a record with a foreign sequence number is dropped",
                $"{frames.Count} of 5 read");
            w.SetFrameSeq(idx, idx);
            r2.Dispose();
        }

        // 3. a writer running flat out while a reader polls: every frame accepted is whole
        {
            int pid2 = pid + 1;
            using var w = new TelemetryWriter(pid2);
            using var r = TelemetryReader.Open(pid2, out _);
            const long total = 400_000;
            var writer = new Thread(() => { for (long i = 0; i < total; i++) w.WriteFrame(Synth(i)); });
            var got = new List<TmFrame>();
            writer.Start();
            long bad = 0, accepted = 0, lastSeq = -1; bool ordered = true;
            while (writer.IsAlive || r.NextFrame < w.FrameCount)
            {
                got.Clear();
                r.ReadFrames(got);
                foreach (var f in got) { accepted++; if (!Consistent(f)) bad++; if (f.Seq <= lastSeq) ordered = false; lastSeq = f.Seq; }
                Thread.SpinWait(200);   // the writer gets ahead, at times a whole ring
            }
            Check(bad == 0 && ordered && accepted + r.FramesLost + r.FramesTorn == total,
                "concurrent writer: no torn frame accepted, every frame read, lost or dropped",
                $"accepted {accepted}, lost {r.FramesLost}, torn {r.FramesTorn}, bad {bad}");
        }

        // ---- benchmark statistics on a hand-computed series (shuffled)
        {
            // 1000 frames: 980 x 10 ms, 10 x 20 ms, 9 x 40 ms, 1 x 100 ms
            var ms = new List<float>();
            for (int i = 0; i < 980; i++) ms.Add(10);
            for (int i = 0; i < 10; i++) ms.Add(20);
            for (int i = 0; i < 9; i++) ms.Add(40);
            ms.Add(100);
            var rnd = new Random(3);
            var series = ms.OrderBy(_ => rnd.Next()).Select((v, i) => new TmFrame { Seq = i, FrameMs = v, Draws = 100, DrawMs = 2, ShadersCompiled = i % 100 == 0 ? 1u : 0 }).ToList();
            var b = Bench.Compute(series, new TmState { Renderer = Tm.RendererD3D12, ModuleVersion = "1.0", GameBuild = "g", Map = "m" });
            Check(b.Frames == 1000 && Near(b.DurationS, 10.46) && Near(b.AvgFps, 1000 / 10.46), "frames, duration, average fps", $"{b.DurationS} s, {b.AvgFps:0.000} fps");
            Check(b.MedianMs == 10 && b.P90Ms == 10 && b.P95Ms == 10 && b.P99Ms == 20 && b.P999Ms == 40 && b.MaxMs == 100,
                "median / p90 / p95 / p99 / p99.9 / max (nearest rank)", $"{b.MedianMs} {b.P90Ms} {b.P95Ms} {b.P99Ms} {b.P999Ms} {b.MaxMs}");
            // 1% low: slowest 10 = 100 + 9 x 40 = 460 ms, mean 46 ms -> 21.739 fps; 0.1% low: the slowest frame, 100 ms -> 10 fps
            Check(Near(b.Low1Fps, 1000.0 / 46) && Near(b.Low01Fps, 10), "1% low and 0.1% low", $"{b.Low1Fps:0.000} / {b.Low01Fps:0.000}");
            Check(b.Stutters2xMedian == 10 && b.StuttersOver50Ms == 1, "stutters: over 2x median, over 50 ms", $"{b.Stutters2xMedian} / {b.StuttersOver50Ms}");
            // E[x^2] = (980*100 + 10*400 + 9*1600 + 10000) / 1000 = 126.4; mean 10.46 -> sd = sqrt(126.4 - 109.4116)
            Check(Near(b.StddevMs, Math.Sqrt(16.9884)), "standard deviation", $"{b.StddevMs:0.0000}");
            Check(b.Averages["draws"] == 100 && b.Averages["draw_ms"] == 2 && Near(b.Averages["frame_ms"], 10.46) && b.ShadersCompiled == 10 &&
                  b.Averages.Count == Bench.Fields.Length && b.Renderer == "D3D12", "per-frame averages, shaders compiled, renderer");
            // a short run: fewer than 100 frames still has a 1% low (the slowest frame)
            var shortRun = new[] { 10f, 10f, 10f, 50f }.Select(v => new TmFrame { FrameMs = v }).ToList();
            var s = Bench.Compute(shortRun);
            Check(Near(s.Low1Fps, 20) && Near(s.Low01Fps, 20) && s.MedianMs == 10, "under 100 frames: 1% low from the slowest frame");

            // generated pictures: beside the game's frames, never among them
            var withGenerated = Bench.Compute(series.Select(f => { f.Generated = 1; return f; }).ToList());
            Check(withGenerated.AvgFps == b.AvgFps && withGenerated.Low1Fps == b.Low1Fps && Bench.GeneratedShare(withGenerated) == 1 &&
                  Bench.Summary(withGenerated).Contains("Game: 96 fps. Shown: 192 pictures per second, 96 of them generated.") && !Bench.Summary(b).Contains("enerated"),
                "generated pictures change no figure of the game and are named apart");
            Check(Bench.ShownLine(71.6, 71.5) == "Game: 72 fps. Shown: 144 pictures per second, 72 of them generated.", "the three figures add up after rounding");
            var refused = Bench.CompareText(b, withGenerated, "a", "b");
            Check(refused.Contains("Not compared: B ran with generated frames, A without") && !refused.Contains("average fps") &&
                  Bench.CompareText(withGenerated, withGenerated, "a", "b").Contains("average fps"), "with and without them is not compared, and why is said");
            Check(Bench.WhyNotComparable(Bench.GeneratedShare(new BenchResult()), Bench.GeneratedShare(b)) == null, "a result from before there were any counts as without");

            // save + load
            var dir = Path.Combine(Path.GetTempPath(), "gthruster64-selftest-" + Environment.ProcessId);
            b.Name = "unit";
            var json = Bench.Save(b, series, 10_000_000, dir);
            var back = Bench.Load(json);
            var csv = File.ReadAllLines(Path.Combine(dir, "unit.frames.csv"));
            Check(back.Frames == b.Frames && back.Low1Fps == b.Low1Fps && back.Averages["draws"] == 100 && back.Map == "m" &&
                  csv.Length == 1001 && csv[0].StartsWith("index,t_ms,frame_ms,"), "bench.json and frames.csv written and read back");

            // the recorder: frames from a reader, from the moment it starts
            int pid3 = pid + 2;
            using (var w = new TelemetryWriter(pid3, Tm.RendererD3D9, "2.0", "gb", "gm_x"))
            using (var r = TelemetryReader.Open(pid3, out _))
            {
                for (int i = 0; i < 50; i++) w.WriteFrame(new TmFrame { FrameMs = 99 });       // before the benchmark
                var rec = new BenchRecorder(r, "rec");
                foreach (var f in series) w.WriteFrame(f);
                w.WriteEvent(Tm.EventShaderCompiled, 1, 0, 0, "a"); w.WriteEvent(Tm.EventShaderPrefetched, 1, 0, 0, "b"); w.WriteEvent(Tm.EventHitch, 60, 0, 0, "c");
                rec.Poll();
                var (rr, _) = rec.Finish(dir);
                Check(rr.Frames == 1000 && Near(rr.Low1Fps, 1000.0 / 46) && rr.Renderer == "D3D9" && rr.Map == "gm_x" &&
                      rr.ShaderCompiledEvents == 1 && rr.ShaderPrefetchedEvents == 1 && rr.HitchEvents == 1 && rr.FramesLost == 0,
                    "benchmark recorder: only frames after the start, events counted", $"{rr.Frames} frames");
            }

            // the overlay's F10 benchmark: the monitor's frames between two toggles
            int pid4 = pid + 3;
            using (var w = new TelemetryWriter(pid4))
            using (var mon = new TelemetryMonitor(pid4, hotkey: false) { SaveDir = dir })
            {
                for (int i = 0; i < 100 && !mon.Connected; i++) Thread.Sleep(20);
                for (int i = 0; i < 30; i++) w.WriteFrame(new TmFrame { FrameMs = 99 });
                Thread.Sleep(100);
                mon.ToggleBenchmark();
                foreach (var f in series) w.WriteFrame(f);
                for (int i = 0; i < 100 && mon.Frames(1e9).Count < 1030; i++) Thread.Sleep(20);
                mon.ToggleBenchmark();
                var lr = mon.LastResult;
                Check(lr != null && lr.Frames == 1000 && Near(lr.Low1Fps, 1000.0 / 46) && File.Exists(mon.LastResultPath),
                    "overlay F10 benchmark: frames between start and stop, saved", lr != null ? $"{lr.Frames} frames" : mon.LastError ?? "no result");
            }

            // ---- compare marks the better run
            var slow = Bench.Compute(series);
            var fastSeries = series.Select(f => { f.FrameMs = f.FrameMs > 30 ? 25 : f.FrameMs * 0.9f; return f; }).ToList();
            var fast = Bench.Compute(fastSeries);
            var rows = Bench.CompareRows(slow, fast).ToDictionary(x => x.Metric);
            Check(rows["average fps"].Winner == "B" && rows["1% low fps"].Winner == "B" && rows["p99 ms"].Winner == "B" &&
                  rows["stutters >50 ms"].Winner == "B" && rows["frames"].Winner == "" && rows["avg draws"].Winner == "",
                "compare: the faster run wins fps, lows, percentiles; counts are not judged");
            var rev = Bench.CompareRows(fast, slow).ToDictionary(x => x.Metric);
            Check(rev["average fps"].Winner == "A" && rev["p99 ms"].Winner == "A" && rows["avg draw_ms"].Winner == "=",
                "compare: swapped inputs mark A; equal values marked =");
            var text = Bench.CompareText(slow, fast, "slow", "fast");
            var fpsLine = text.Split('\n').First(l => l.StartsWith("average fps"));
            Check(fpsLine.TrimEnd().EndsWith("B") && fpsLine.Contains('%'), "compare table: delta, % change and the better run", fpsLine.Trim());
            try { Directory.Delete(dir, true); } catch { }
        }
        RunProfile(pid + 10);
        RunStress();
        return Finish();
    }

    // ---- stress test: results as the scenario writes them (util.TableToJSON), scored and reported
    static string StressJson(string id, string mode, double ms, int focusLost = 0, double spikeMs = 0)
    {
        var sb = new System.Text.StringBuilder();
        sb.Append($"{{\"version\":1,\"id\":\"{id}\",\"mode\":\"{mode}\",\"map\":\"rp_test\",\"width\":1920,\"height\":1080,");
        sb.Append($"\"focusLostFrames\":{focusLost},\"entities\":900,\"gmodVersion\":\"2024.01.01\",\"branch\":\"x86-64\",\"jit\":\"LuaJIT 2.1.0-beta3\",\"phases\":[");
        string[] names = { "flyover", "props", "vehicles", "npcs", "lua", "chaos" };
        for (int i = 0; i < 6; i++) sb.Append($"{(i > 0 ? "," : "")}{{\"name\":\"{names[i]}\",\"label\":\"Scene {i + 1}\",\"start\":{i * 20},\"len\":20}}");
        sb.Append("],\"workloads\":[[\"chatbox\",6000,120.5],[\"vehicle lights\",6000,80.25]],\"frames\":[");
        double t = 0; bool firstFrame = true;
        for (int ph = 1; ph <= 6; ph++)
            for (int k = 0; k < 1000; k++)
            {
                double f = ms * ph;                                   // scene n runs at ms * n
                if (spikeMs > 0 && k < 10) f = spikeMs;               // 1% of the frames slow
                t += f / 1000;
                sb.Append($"{(firstFrame ? "" : ",")}[{t.ToString(System.Globalization.CultureInfo.InvariantCulture)},{f.ToString(System.Globalization.CultureInfo.InvariantCulture)},{ph},0.5]");
                firstFrame = false;
            }
        sb.Append("]}");
        return sb.ToString();
    }

    static void RunStress()
    {
        var stock = Stress.Parse(StressJson("s1", "stock", 10, spikeMs: 100), "{\"phases\":{\"lua\":{\"ticks\":600,\"avgTickMs\":15.2}},\"workloads\":[[\"sql (server)\",100,4.5]]}");
        Check(stock.Workloads.Count == 3 && stock.Workloads[0].Name == "chatbox" && stock.Workloads[0].Calls == 6000 && stock.Workloads[2].Server && stock.Workloads[2].Ms == 4.5,
            "stress: Lua workloads from the client and server results", string.Join(", ", stock.Workloads.Select(w => w.Name)));
        Check(Stress.ScenarioLuaError("Map: x\n[ERROR] addons/gt64_stress/lua/autorun/gt64_stress.lua:612: attempt to call method 'Foo' (a nil value)\n  1. fn - addons/...\n")?.Contains(":612: attempt to call") == true
              && Stress.ScenarioLuaError("[ERROR] lua/autorun/other_addon.lua:5: attempt to index nil\nMap: x\n") == null,
            "stress: a Lua error in the test script is found in the console log, other addons' errors are not");
        var cp = Stress.CallerPaths(new[]
        {
            new[] { "root", "a!Draw", "b!Trace", "c!Leaf" }, new[] { "root", "a!Draw", "b!Trace", "c!Leaf" },
            new[] { "root", "a!Think", "b!Trace", "b!Trace", "c!Leaf" }, new[] { "root", "d!Other" },
        }, new[] { "c!Leaf", "x!Missing" }, 0.5);
        Check(cp.Count == 1 && cp[0].Fn == "c!Leaf" && cp[0].Paths.Count == 2 && cp[0].Paths[0].Path == "b!Trace < a!Draw < root" && cp[0].Paths[0].Ms == 1.0
              && cp[0].Paths[1].Path == "b!Trace < a!Think < root",
            "stress: profile caller paths group a function's samples by the frames above it (repeats folded), most time first",
            cp.Count > 0 ? string.Join(" | ", cp[0].Paths.Select(x => x.Path)) : "none");
        var ha = Stress.HotAddresses(new[] { (new[] { "r", "e!f" }, 0x180001010UL), (new[] { "r", "e!f" }, 0x180001010UL), (new[] { "r", "e!f" }, 0x180001020UL), (new[] { "r", "x!g" }, 0x5UL) },
            new[] { "e!f" }, new List<ModInfo> { new ModInfo(0x180000000UL, 0x180100000UL, @"C:\g\engine.dll") }, 0.5);
        Check(ha.Count == 1 && ha[0].Addrs.Count == 2 && ha[0].Addrs[0].Addr == "engine+1010" && ha[0].Addrs[0].Ms == 1.0 && ha[0].Addrs[1].Addr == "engine+1020",
            "stress: profile names the hottest instructions of a function as module+offset", ha.Count > 0 ? string.Join(", ", ha[0].Addrs.Select(x => x.Addr)) : "none");
        Check(stock.Problem == null && stock.Phases.Count == 6 && stock.Frames.Count == 6000 && stock.ServerTickMs["lua"] == 15.2,
            "stress: a result in the scenario's JSON parses (scenes, frames, server ticks)", $"{stock.Frames.Count} frames");
        var ph = Stress.PhaseStats(Stress.Parse(StressJson("a", "addon", 10), null));
        Check(Near(ph[0].AvgFps, 100) && Near(ph[1].AvgFps, 50) && Near(ph[0].Low1, 100) && Near(ph[0].P50Ms, 10),
            "stress: per-scene FPS, 1% low and median from the frame times", $"{ph[0].AvgFps:0.###} / {ph[1].AvgFps:0.###}");
        var sp = Stress.PhaseStats(stock);
        Check(Near(sp[0].Low1, 10) && Near(sp[0].MaxMs, 100) && sp[0].Stutters > 0,
            "stress: 1% of frames at 100 ms gives a 10 FPS 1% low and counts as stutter", $"1% low {sp[0].Low1:0.##}");
        var even = new List<Stress.Stats> { new() { Frames = 1, AvgFps = 100, Low1 = 50 }, new() { Frames = 1, AvgFps = 100, Low1 = 50 } };
        Check(Stress.Score(even) == 850, "stress: score = 10 x (0.7 x geomean avg + 0.3 x geomean 1% low)", Stress.Score(even).ToString());

        var passes = new List<Stress.PassData>
        {
            Stress.Parse(StressJson("w1", "stock", 40), null), Stress.Parse(StressJson("w2", "addon", 40), null),     // warm-ups: slow, not scored
            Stress.Parse(StressJson("s1", "stock", 10), null), Stress.Parse(StressJson("a1", "addon", 5), null),
            Stress.Parse(StressJson("s2", "stock", 10), null), Stress.Parse(StressJson("a2", "addon", 5, focusLost: 3000), null),   // lost focus: not scored
        };
        passes[0].Warmup = passes[1].Warmup = true;
        for (int i = 0; i < passes.Count; i++) { passes[i].Pass = i / 2 + 1; passes[i].Mode = i % 2 == 0 ? "stock" : "addon"; }
        var res = Stress.Results(passes);
        var st = res.First(r => r.Mode == "stock"); var ad = res.First(r => r.Mode == "addon");
        Check(st.Scored.Count == 2 && ad.Scored.Count == 1 && passes[5].Problem != null,
            "stress: warm-ups and a pass that lost focus are not scored", passes[5].Problem ?? "");
        Check(Near(st.Phases[0].AvgFps, 100) && Near(ad.Phases[0].AvgFps, 200) && ad.Score > st.Score,
            "stress: medians per mode, the faster mode scores higher", $"stock {st.Score}, addon {ad.Score}");
        var text = Stress.Text(passes);
        Check(text.Contains("gThruster64 vs stock: score +100%"), "stress: console summary gives the change", text.Split('\n').Last(l => l.Length > 0).Trim());
        var html = Stress.Report(passes, "selftest", new Dictionary<string, string> { ["CPU"] = "test cpu" });
        if (Environment.GetEnvironmentVariable("GT64_STRESS_PREVIEW") is string preview) File.WriteAllText(preview, html);   // to look at the report
        Check(html.StartsWith("<!DOCTYPE html>") && html.Contains("Garry's Mod stress test") && html.Contains(">" + st.Score + "<") && html.Contains(">" + ad.Score + "<")
              && html.Contains("not scored: the game window lost focus") && html.Contains("warm-up, not scored") && html.Contains("test cpu") && html.Contains("Lua workloads") && html.Contains(">vehicle lights<") && html.TrimEnd().EndsWith("</html>"),
            "stress: report has both scores, pass status, system and is complete");
        Check(System.Text.RegularExpressions.Regex.Matches(html, "<svg").Count == 3 && System.Text.RegularExpressions.Regex.Matches(html, "data-t=").Count == 24,
            "stress: two bar charts (6 scenes x 2 modes, each bar with a tooltip) and the frame-time chart");

        var root = Path.Combine(Path.GetTempPath(), "gt64-stress-" + Environment.ProcessId);
        try
        {
            var game = Path.Combine(root, "steamapps", "common", "GarrysMod");
            Directory.CreateDirectory(Path.Combine(game, "garrysmod", "maps"));
            File.WriteAllText(Path.Combine(game, "garrysmod", "maps", "gm_local.bsp"), "VBSP");
            var ws = Path.Combine(root, "steamapps", "workshop", "content", "4000", "123");
            Directory.CreateDirectory(ws);
            File.WriteAllBytes(Path.Combine(ws, "map.gma"), System.Text.Encoding.ASCII.GetBytes("GMAD\0\0maps/rp_workshop.bsp\0more"));
            Check(Stress.MapInstalled(game, "gm_local") && Stress.MapInstalled(game, "rp_workshop") && !Stress.MapInstalled(game, "rp_missing"),
                "stress: maps found in garrysmod/maps and in subscribed workshop addons");
        }
        finally { try { Directory.Delete(root, true); } catch { } }
        Check(!Stress.AllAddonsMounted("Attempting to load Chromium...\nMounted 0 of 7 workshop addons!\n")
              && Stress.AllAddonsMounted("Mounted 0 of 7 workshop addons!\nAddons have changes - remounting\nMounted 7 of 7 workshop addons!\n")
              && !Stress.AllAddonsMounted("Mounted 7 of 7 workshop addons!\nMounted 0 of 8 workshop addons!\n") && !Stress.AllAddonsMounted(""),
            "stress: the map waits until the console log's last mount line has every workshop addon mounted");
        Check(typeof(Stress).Assembly.GetManifestResourceStream("gt64_stress.lua") is Stream lua && lua.Length > 1000,
            "stress: the scenario is embedded in the tool");
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)] static extern IntPtr LoadLibraryExW(string path, IntPtr file, uint flags);
    [DllImport("kernel32.dll")] static extern bool FreeLibrary(IntPtr h);
    [DllImport("kernel32.dll", CharSet = CharSet.Ansi)] static extern IntPtr GetProcAddress(IntPtr h, string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr GetModuleHandleW(string name);

    /// <summary>The in-game profiler's side: the sample ring, naming addresses, and the report.</summary>
    static unsafe void RunProfile(int pid)
    {
        Console.WriteLine("profile:");
        Check(sizeof(PfHeader) == 96 && sizeof(PfSample) == 544 && Pf.BlockSize == 96 + 8192 * 544 &&
              Marshal.OffsetOf<PfHeader>("Request") == 32 && Marshal.OffsetOf<PfHeader>("KeepAliveMs") == 40 &&
              Marshal.OffsetOf<PfHeader>("SampleCount") == 56 && Marshal.OffsetOf<PfSample>("Pc") == 32,
            "profile struct sizes and offsets match profiler.h", $"header {sizeof(PfHeader)}, sample {sizeof(PfSample)}");
        Check(ProfileReader.Open(pid, out var why0) == null && why0 != null, "no profile block: no reader", why0);

        // addresses with known names: exports of kernel32 and ntdll in this process
        IntPtr k32 = GetModuleHandleW("kernel32.dll"), nt = GetModuleHandleW("ntdll.dll");
        ulong Exp(IntPtr m, string n, int off) => (ulong)GetProcAddress(m, n) + (ulong)off;
        ulong leafGame = Exp(k32, "GetCurrentProcessId", 2), callerGame = Exp(k32, "GetProcAddress", 8);
        ulong leafRender = Exp(k32, "QueryPerformanceCounter", 3), wait = Exp(nt, "NtWaitForSingleObject", 0x14);
        var mods = ProfileReport.Modules(Environment.ProcessId);

        // ---- the ring: request, keep-alive, samples, stop
        using (var w = new ProfileWriter(pid))
        {
            using var r = ProfileReader.Open(pid, out var why);
            Check(r != null, "the reader opens the profile block and wake event", why ?? "");
            if (r == null) return;
            Check(!w.Requested, "idle until a recording starts");
            r.Start();
            Check(w.Requested && w.WaitWake(1000) && Math.Abs(w.KeepAlive - Environment.TickCount64) < 2000, "start: request, keep-alive and the wake event");
            var data = new ProfileData();
            for (int i = 0; i < 100; i++) w.Write(i % 2 == 0 ? Pf.RoleGame : Pf.RoleRender, i % 2 == 0 ? 11u : 22u, 1000 + i,
                i % 2 == 0 ? new[] { leafGame, callerGame } : new[] { leafRender });
            int got = r.Poll(data);
            Check(got == 100 && data.Samples.Count == 100 && data.Table.Stacks.Count == 2 && data.Samples[0].Qpc == 1000 &&
                  data.Samples[1].Role == Pf.RoleRender && data.Samples[1].Tid == 22 && data.Table.Stacks[data.Samples[0].Stack].SequenceEqual(new[] { leafGame, callerGame }),
                "100 samples round trip, stacks interned", $"{got} read, {data.Table.Stacks.Count} distinct stacks");
            Check(data.Taken == 100 && data.QpcFrequency == Stopwatch.Frequency && data.GameTid == 11 && data.RenderTid == 22, "sampler counters and thread ids");
            for (int i = 0; i < Pf.SampleCapacity + 50; i++) w.Write(Pf.RoleGame, 11, 5000 + i, new[] { leafGame });
            var data2 = new ProfileData();
            r.Poll(data2);
            // 8242 written past the reader: 50 overwritten; the oldest left shares its slot with the next write (dropped)
            Check(data2.Lost == 50 && data2.Torn == 1 && data2.Samples.Count == Pf.SampleCapacity - 1, "a reader a whole ring behind loses the overwritten samples",
                $"lost {data2.Lost}, torn {data2.Torn}, read {data2.Samples.Count}");
            r.Stop();
            Check(!w.Requested, "stop clears the request");
        }

        // ---- naming: an export, a wait, and the module's own functions from its PDB
        {
            var cap = new Capture { Modules = mods, Stacks = new() { new[] { leafGame, callerGame }, new[] { wait, callerGame } } };
            var sym = new Symbolizer(cap); sym.Precompute();
            var a = sym.Stack(0);
            Check(a.Frames.Length == 2 && a.Frames[1] == "kernel32!GetCurrentProcessId" && a.Frames[0] == "kernel32!GetProcAddress",
                "addresses in a loaded module are named (root first)", string.Join(" <- ", a.Frames));
            var b = sym.Stack(1);
            Check(b.Frames[^1] == "ntdll!NtWaitForSingleObject" && ProfileReport.WaitKind(b) == Cat.WSync && ProfileReport.WaitKind(a) == -1,
                "a sample in a wait is a wait, not CPU", b.Frames[^1]);
            var dll = Path.Combine(AppContext.BaseDirectory, "gthruster64-ingame.dll");
            if (File.Exists(dll) && File.Exists(Path.ChangeExtension(dll, ".pdb")))
            {
                IntPtr h = LoadLibraryExW(dll, IntPtr.Zero, 0x1);   // DONT_RESOLVE_DLL_REFERENCES: mapped, DllMain not run
                ulong f = h != IntPtr.Zero ? (ulong)GetProcAddress(h, "GtOptionLookupNs") : 0;
                var cap2 = new Capture { Modules = new() { new ModInfo((ulong)h, (ulong)h + 0x4000000, dll) }, Stacks = new() { new[] { f + 4 } } };
                var sym2 = new Symbolizer(cap2); sym2.Precompute();
                string n = sym2.Stack(0).Frames[0];
                Check(f != 0 && n == "gthruster64-ingame!GtOptionLookupNs", "the module's functions are named from its PDB", n);
                if (h != IntPtr.Zero) FreeLibrary(h);
            }
            else Console.WriteLine("  skip  gthruster64-ingame.dll with its PDB is not beside this tool");
        }

        // ---- a report from synthetic frames and samples
        var dir = Path.Combine(Path.GetTempPath(), "gthruster64-profiletest-" + Environment.ProcessId);
        try
        {
            long freq = Stopwatch.Frequency, q = 1_000_000;
            var frames = new List<TmFrame>();
            var prof = new ProfileData { QpcFrequency = freq, Taken = 4200, SuspendedTicks = 4200 * freq / 100000, WorkTicks = 4200 * freq / 50000 };
            for (int i = 0; i < 300; i++)
            {
                float ms = i == 150 ? 40 : 7;
                long start = q;
                q += (long)(ms * freq / 1000);
                frames.Add(new TmFrame { Seq = i, QpcEnd = q, FrameMs = ms, GameMs = ms - 1, DrawMs = 3, Draws = 2000 });
                for (long t = start; t < q; t += freq / 1000)
                {
                    // the game thread: mostly GetCurrentProcessId under GetProcAddress, a fifth of it waiting
                    bool waiting = (t / (freq / 1000)) % 5 == 0;
                    prof.Add(t, Pf.RoleGame, 11, waiting ? new[] { wait, callerGame } : new[] { leafGame, callerGame }, false);
                    prof.Add(t + 1, Pf.RoleRender, 22, new[] { leafRender, callerGame }, false);
                }
            }
            var state = new TmState { ProcessId = 1234, Renderer = Tm.RendererD3D12, Map = "gm_test", QpcFrequency = freq };
            var bench = Bench.Compute(frames, state); bench.Name = "profiletest";
            var rep = ProfileReport.Build("profiletest", frames, new List<TmEvent>(), prof, mods, state, freq, bench, out _);
            Check(rep.gameHot?.self.Length > 0 && rep.gameHot.self[0].s == "kernel32!GetCurrentProcessId" &&
                  rep.gameHot.inclusive.Any(x => x.s == "kernel32!GetProcAddress") && !rep.gameHot.self.Any(x => x.s.Contains("NtWait")),
                "game thread's hottest functions: self and inclusive, waits left out", rep.gameHot?.self.FirstOrDefault()?.s ?? "none");
            Check(rep.renderHot?.self.Length > 0 && rep.renderHot.self[0].s == "kernel32!QueryPerformanceCounter", "render thread's hottest functions",
                rep.renderHot?.self.FirstOrDefault()?.s ?? "none");
            double cpuPerFrame = rep.gameHot.cpuMsPerFrame, waitShare = rep.frames.Average(f => f.w[Cat.WSync] / f.d);
            Check(Math.Abs(cpuPerFrame - 0.8 * 7.1) < 0.6 && Math.Abs(waitShare - 0.2) < 0.06,
                "frames split into CPU and waits by the samples", $"cpu {cpuPerFrame:0.00} ms per frame, wait share {waitShare:0.00}");
            Check(rep.stats.frames == 300 && rep.stats.spikes == 1 && rep.frames[150].spike && rep.flame?.c?.Length > 0, "frame statistics, spike and flame graph");
            var html = ProfileReport.Write(Path.Combine(dir, "profiletest.html"), "profiletest", frames, new List<TmEvent>(), prof, mods, state, freq, bench);
            var text = File.ReadAllText(html);
            Check(text.Contains("kernel32!GetCurrentProcessId") && text.Contains("kernel32!QueryPerformanceCounter") && text.Contains("id=\"hotGame\"") &&
                  text.Contains("gameHot") && !text.Contains("/*__DATA__*/null"), "the HTML report holds the data and the hottest function tables", html);

            // ---- the companion's F10: frames, events and the module's samples into the three files
            int pid2 = pid + 1;
            using (var tw = new TelemetryWriter(pid2))
            using (var pw = new ProfileWriter(pid2))
            using (var mon = new TelemetryMonitor(pid2, hotkey: false) { SaveDir = dir, ModulesPid = Environment.ProcessId })
            {
                for (int i = 0; i < 100 && !mon.Connected; i++) Thread.Sleep(20);
                mon.ToggleBenchmark();
                bool requested = pw.Requested && mon.Profiling;
                for (int i = 0; i < 200; i++)
                {
                    var f = new TmFrame { FrameMs = 7 };
                    tw.WriteFrame(f);
                    pw.Write(Pf.RoleGame, 11, Stopwatch.GetTimestamp(), new[] { leafGame, callerGame });
                    pw.Write(Pf.RoleRender, 22, Stopwatch.GetTimestamp(), new[] { leafRender });
                    if (i % 20 == 0) Thread.Sleep(20);
                }
                Thread.Sleep(100);
                mon.ToggleBenchmark();
                bool stopped = !pw.Requested;
                mon.ReportTask.Wait(60000);
                var name = mon.LastResult?.Name ?? "?";
                var h = mon.LastReportPath;
                bool three = File.Exists(Path.Combine(dir, name + ".bench.json")) && File.Exists(Path.Combine(dir, name + ".frames.csv")) && h != null && File.Exists(h);
                Check(requested && stopped && three && File.ReadAllText(h).Contains("kernel32!GetCurrentProcessId"),
                    "F10 in the companion: profiling on, then NAME.bench.json, NAME.frames.csv and NAME.html with named functions",
                    $"requested {requested}, stopped {stopped}, files {three}: {h ?? mon.LastReportError ?? "no report"}");
            }
        }
        finally { if (Environment.GetEnvironmentVariable("GT64_KEEP_REPORTS") != "1") try { Directory.Delete(dir, true); } catch { } }
    }

    static int Finish()
    {
        Console.WriteLine(fails == 0 ? "selftest-telemetry: PASS" : $"selftest-telemetry: FAIL ({fails})");
        return fails == 0 ? 0 : 1;
    }
}
