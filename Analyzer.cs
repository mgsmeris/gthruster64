using System.Text.Json;
using System.Collections.Concurrent;

namespace GThruster64;

static class Analyzer
{
    record struct Interval(double A, double B, int Cat, string Site, string Waker);

    public static Capture Load(string etlPath, string processName)
    {
        var cachePath = Capture.CachePath(etlPath);
        if (File.Exists(cachePath) && File.GetLastWriteTimeUtc(cachePath) >= File.GetLastWriteTimeUtc(etlPath))
        {
            var sw = System.Diagnostics.Stopwatch.StartNew();
            var c = Capture.Load(cachePath);
            if (c != null) { Console.WriteLine($"Loaded cache {Path.GetFileName(cachePath)} in {sw.Elapsed.TotalSeconds:0.0}s"); return c; }
        }
        var cap = TraceReader.Read(etlPath, processName);
        cap.Save(cachePath);
        Console.WriteLine($"  cached to {Path.GetFileName(cachePath)} ({new FileInfo(cachePath).Length / 1048576} MB); re-analysis will skip the .etl");
        return cap;
    }

    public static void Run(string etlPath, string htmlPath, string processName)
    {
        var total = System.Diagnostics.Stopwatch.StartNew();
        Console.WriteLine($"Opening {etlPath} ...");
        var cap = Load(etlPath, processName);
        int pid = cap.Pid;
        double interval = cap.IntervalMs;
        var samples = cap.Samples;
        var switches = cap.Switches;
        var readies = cap.Readies;
        var files = cap.Files;
        var presents = cap.Presents;
        var markers = cap.Markers;
        double sessionStart = cap.SessionStart, sessionStop = cap.SessionStop;
        Console.WriteLine($"Process {cap.ProcessName} (pid {pid}), {samples.Count * interval / 1000:0.0} s of CPU sampled, sampling every {interval} ms");
        Console.WriteLine($"  {samples.Count:N0} CPU samples, {switches.Count:N0} context switches, {presents.Count:N0} present events, {markers.Count} markers");

        var sym = new Symbolizer(cap);
        var symTime = System.Diagnostics.Stopwatch.StartNew();
        sym.Precompute();
        Console.WriteLine($"  named {cap.Stacks.Count:N0} stacks in {symTime.Elapsed.TotalSeconds:0.0}s");

        // ---- frames --------------------------------------------------------------------
        string frameSource = "none";
        int mainTid;
        List<double> boundaries;
        var bestSource = presents.GroupBy(p => p.Source)
            .Select(g => (src: g.Key, top: g.GroupBy(p => p.Tid).OrderByDescending(t => t.Count()).First()))
            .OrderBy(x => x.src == "D3D9" ? 0 : x.src == "DXGI" ? 1 : 2)
            .FirstOrDefault(x => x.top.Count() > 10);
        if (bestSource.top != null)
        {
            frameSource = bestSource.src;
            mainTid = bestSource.top.Key;
            boundaries = bestSource.top.Select(p => p.T).OrderBy(t => t).ToList();
        }
        else
        {
            // No frame events: use 50 ms windows on the busiest thread.
            mainTid = samples.GroupBy(s => s.Tid).OrderByDescending(g => g.Count()).First().Key;
            double t0 = samples.Min(s => s.T), t1 = samples.Max(s => s.T);
            boundaries = new();
            for (double t = t0; t < t1; t += 50) boundaries.Add(t);
            Console.WriteLine("warning: no present events found; using 50 ms windows instead of frames.");
        }
        if (!double.IsNaN(sessionStart)) boundaries.RemoveAll(t => t < sessionStart);
        if (!double.IsNaN(sessionStop)) boundaries.RemoveAll(t => t > sessionStop);
        int nFrames = boundaries.Count - 1;
        if (nFrames < 2) throw new Exception("Too few frames in the trace.");
        Console.WriteLine($"  presenting thread {mainTid}, {nFrames:N0} frames from {frameSource}");

        // With queued rendering (mat_queue_mode 2 / auto) the thread that presents is the
        // render thread; the game thread runs the simulation and Lua and hands frames to
        // it. Break frames down on the game thread: the busy thread that wakes the
        // presenter: the thread that spends the most time inside client.dll.
        int renderTid = mainTid;
        var gameHits = new Dictionary<int, int>();
        foreach (var s in samples)
        {
            if (s.Tid == renderTid) continue;
            if (Array.IndexOf(sym.Stack(s.Stack).FrameCats, Cat.Game) >= 0)
                gameHits[s.Tid] = gameHits.GetValueOrDefault(s.Tid) + 1;
        }
        int renderGameHits = samples.Count(s => s.Tid == renderTid && Array.IndexOf(sym.Stack(s.Stack).FrameCats, Cat.Game) >= 0);
        var top = gameHits.OrderByDescending(kv => kv.Value).FirstOrDefault();
        if (top.Value > 0 && top.Value > renderGameHits)
        {
            mainTid = top.Key;
            Console.WriteLine($"  queued rendering: game thread {mainTid} feeds render thread {renderTid}; breaking frames down on the game thread");
        }
        else renderTid = -1;

        // ---- main thread off-CPU intervals ---------------------------------------------
        var mainFiles = files.Where(f => f.Tid == mainTid).OrderBy(f => f.T).ToList();
        var mainReadies = readies.Where(r => r.Awakened == mainTid).OrderBy(r => r.T).ToList();
        var intervals = new List<Interval>();
        double offStart = -1; int offReason = 0, offState = 0, offStack = -1;
        foreach (var s in switches)
        {
            if (s.OldTid == mainTid) { offStart = s.T; offReason = s.Reason; offState = s.OldState; offStack = s.OutStack; }
            if (s.NewTid == mainTid && offStart >= 0)
            {
                // where it blocked: the stack seen at switch-out, else the one at switch-in
                int blockStack = offStack >= 0 ? offStack : s.InStack;
                var (cat, site, waker) = ClassifyWait(sym, blockStack, offStart, s.T, offReason, offState, mainFiles, mainReadies, pid);
                intervals.Add(new(offStart, s.T, cat, site, waker));
                offStart = -1;
            }
        }

        // ---- per-frame accounting -------------------------------------------------------
        var mainSamples = samples.Where(s => s.Tid == mainTid).OrderBy(s => s.T).ToList();
        var frames = new List<FrameOut>(nFrames);
        int si = 0, ii = 0;
        var flameAll = new Flame();
        var flameSpike = new Flame();
        var frameSampleRanges = new (int a, int b)[nFrames];

        for (int f = 0; f < nFrames; f++)
        {
            double a = boundaries[f], b = boundaries[f + 1], dur = b - a;
            var cpu = new double[Cat.Cpu.Length];
            var wait = new double[Cat.Wait.Length];
            var waitSites = new Dictionary<string, double>();

            while (ii < intervals.Count && intervals[ii].B <= a) ii++;
            for (int k = ii; k < intervals.Count && intervals[k].A < b; k++)
            {
                var iv = intervals[k];
                double ov = Math.Min(b, iv.B) - Math.Max(a, iv.A);
                if (ov <= 0) continue;
                wait[iv.Cat] += ov;
                var label = iv.Waker != null ? $"{iv.Site}  ←  {iv.Waker}" : iv.Site;
                waitSites[label] = waitSites.GetValueOrDefault(label) + ov;
            }
            double offTotal = wait.Sum();
            double onCpu = Math.Max(0, dur - offTotal);

            while (si < mainSamples.Count && mainSamples[si].T < a) si++;
            int sStart = si;
            var counts = new int[Cat.Cpu.Length];
            var sites = new Dictionary<string, int>();
            int luaHits = 0, n = 0;
            while (si < mainSamples.Count && mainSamples[si].T < b)
            {
                var info = sym.Stack(mainSamples[si].Stack);
                counts[info.Owner]++;
                sites[info.Site] = sites.GetValueOrDefault(info.Site) + 1;
                if (info.TouchesLua) luaHits++;
                n++; si++;
            }
            frameSampleRanges[f] = (sStart, si);
            if (n == 0) cpu[Cat.Unsampled] = onCpu;
            else for (int c = 0; c < counts.Length; c++) cpu[c] = onCpu * counts[c] / n;

            frames.Add(new FrameOut
            {
                t = Math.Round(a, 3),
                d = Math.Round(dur, 3),
                c = cpu.Select(x => Math.Round(x, 3)).ToArray(),
                w = wait.Select(x => Math.Round(x, 3)).ToArray(),
                lua = Math.Round(n == 0 ? 0 : onCpu * luaHits / n, 3),
                n = n,
                sites = sites.OrderByDescending(kv => kv.Value).Take(8)
                    .Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(onCpu * kv.Value / n, 3) }).ToArray(),
                waits = waitSites.OrderByDescending(kv => kv.Value).Take(6)
                    .Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(kv.Value, 3) }).ToArray(),
            });
        }

        // file activity per frame (whole process)
        var sortedFiles = files.OrderBy(f => f.T).ToList();
        int fp = 0;
        for (int f = 0; f < nFrames; f++)
        {
            double a = frames[f].t, b = a + frames[f].d;
            while (fp < sortedFiles.Count && sortedFiles[fp].T < a) fp++;
            var agg = new Dictionary<string, FileOut>();
            for (int k = fp; k < sortedFiles.Count && sortedFiles[k].T < b; k++)
            {
                var op = sortedFiles[k];
                var name = ShortPath(op.File);
                if (!agg.TryGetValue(name, out var fo)) agg[name] = fo = new FileOut { f = name };
                fo.kb += op.Bytes / 1024.0;
                if (op.Tid == mainTid) fo.main = true;
                if (op.Disk) { fo.disk = true; fo.diskMs += op.DiskMs; }
            }
            if (agg.Count > 0)
                frames[f].files = agg.Values.OrderByDescending(x => x.disk).ThenByDescending(x => x.main).ThenByDescending(x => x.kb)
                    .Take(10).Select(x => { x.kb = Math.Round(x.kb, 1); x.diskMs = Math.Round(x.diskMs, 2); return x; }).ToArray();
        }

        // ---- statistics + spike detection -----------------------------------------------
        var durs = frames.Select(f => f.d).OrderBy(x => x).ToArray();
        double Pct(double p) => durs[Math.Clamp((int)Math.Ceiling(p * durs.Length) - 1, 0, durs.Length - 1)];
        double median = Pct(0.5);
        double spikeThreshold = Math.Max(median * 1.8, median + 4);
        var spikeIdx = Enumerable.Range(0, nFrames).Where(i => frames[i].d >= spikeThreshold).ToList();
        var normalIdx = Enumerable.Range(0, nFrames).Where(i => frames[i].d < spikeThreshold).ToList();

        int nb = Cat.Cpu.Length + Cat.Wait.Length;
        double[] Buckets(FrameOut fr) => fr.c.Concat(fr.w).ToArray();
        var baseline = new double[nb];
        foreach (var i in normalIdx) { var bk = Buckets(frames[i]); for (int k = 0; k < nb; k++) baseline[k] += bk[k]; }
        for (int k = 0; k < nb; k++) baseline[k] /= Math.Max(1, normalIdx.Count);
        string BucketName(int k) => k < Cat.Cpu.Length ? Cat.Cpu[k] : Cat.Wait[k - Cat.Cpu.Length];

        foreach (var i in spikeIdx)
        {
            var bk = Buckets(frames[i]);
            int best = 0; double bestEx = double.MinValue;
            for (int k = 0; k < nb; k++) { var ex = bk[k] - baseline[k]; if (ex > bestEx) { bestEx = ex; best = k; } }
            frames[i].spike = true;
            frames[i].cause = BucketName(best);
            frames[i].excess = Math.Round(bestEx, 2);
            var (sa, sb) = frameSampleRanges[i];
            for (int s = sa; s < sb; s++) flameSpike.Add(sym.Stack(mainSamples[s].Stack), interval);
        }
        foreach (var s in mainSamples) flameAll.Add(sym.Stack(s.Stack), interval);

        double capture = boundaries[^1] - boundaries[0];
        var luaOut = LuaAnalysis(cap, frames, boundaries, spikeIdx.ToHashSet());
        var gcOut = GcAnalysis(cap, frames, boundaries);
        var worst1 = durs.Skip((int)(durs.Length * 0.99)).ToArray();
        var worst01 = durs.Skip((int)(durs.Length * 0.999)).ToArray();

        // ---- threads ---------------------------------------------------------------------
        var threads = samples.GroupBy(s => s.Tid).Select(g =>
        {
            var owners = new int[Cat.Cpu.Length];
            var siteCounts = new Dictionary<string, int>();
            foreach (var s in g)
            {
                var info = sym.Stack(s.Stack);
                owners[info.Owner]++;
                siteCounts[info.Site] = siteCounts.GetValueOrDefault(info.Site) + 1;
            }
            int top = Array.IndexOf(owners, owners.Max());
            return new ThreadOut
            {
                tid = g.Key,
                main = g.Key == mainTid,
                name = g.Key == renderTid ? "render thread (presents frames)" : "",
                cpuMs = Math.Round(g.Count() * interval, 1),
                util = Math.Round(g.Count() * interval / capture * 100, 1),
                cat = Cat.Cpu[top],
                site = siteCounts.OrderByDescending(kv => kv.Value).First().Key,
            };
        }).OrderByDescending(t => t.cpuMs).Take(24).ToArray();

        // ---- markers -> nearest bad frame (user reacts after the hitch) -----------------
        var markerOut = markers.Select(m =>
        {
            int best = -1; double bestD = 0;
            for (int i = 0; i < nFrames; i++)
            {
                if (frames[i].t < m - 1500 || frames[i].t > m + 150) continue;
                if (frames[i].d > bestD) { bestD = frames[i].d; best = i; }
            }
            return new MarkerOut { t = Math.Round(m, 1), frame = best };
        }).ToArray();

        var totals = new double[nb];
        foreach (var fr in frames) { var bk = Buckets(fr); for (int k = 0; k < nb; k++) totals[k] += bk[k]; }

        var report = new ReportOut
        {
            tool = "gthruster64 0.2",
            trace = Path.GetFileName(etlPath),
            created = DateTime.Now.ToString("yyyy-MM-dd HH:mm"),
            process = $"{cap.ProcessName} (pid {pid})",
            frameSource = frameSource,
            mainTid = mainTid,
            renderTid = renderTid,
            sampleMs = Math.Round(interval, 4),
            cpuCats = Cat.Cpu,
            waitCats = Cat.Wait,
            stats = new StatsOut
            {
                seconds = Math.Round(capture / 1000, 2),
                frames = nFrames,
                avgFps = Math.Round(nFrames / (capture / 1000), 1),
                low1 = Math.Round(1000 / worst1.Average(), 1),
                low01 = Math.Round(1000 / worst01.Average(), 1),
                p50 = Math.Round(median, 2),
                p95 = Math.Round(Pct(0.95), 2),
                p99 = Math.Round(Pct(0.99), 2),
                max = Math.Round(durs[^1], 2),
                spikeThreshold = Math.Round(spikeThreshold, 2),
                spikes = spikeIdx.Count,
                mainBusyPct = Math.Round(frames.Sum(f => f.c.Sum()) / capture * 100, 1),
                luaPct = Math.Round(frames.Sum(f => f.lua) / capture * 100, 1),
            },
            totalsMs = totals.Select(x => Math.Round(x, 1)).ToArray(),
            baselineMs = baseline.Select(x => Math.Round(x, 3)).ToArray(),
            frames = frames,
            markers = markerOut,
            threads = threads,
            flame = flameAll.ToOut(0.0005),
            flameSpikes = flameSpike.Total > 0 ? flameSpike.ToOut(0.001) : null,
            lua = luaOut,
            gc = gcOut,
            diag = cap.Diag.OrderByDescending(kv => kv.Value).Take(30).Select(kv => $"{kv.Value,8}  {kv.Key}").ToArray(),
        };

        // ---- where the render thread's time goes: hottest functions, self and inclusive --------
        // (queued rendering: the material system's draws run there; named from PDBs when present)
        {
            report.gameHot = HotFunctions(samples.Where(s => s.Tid == mainTid), sym, interval, nFrames);
            Console.WriteLine($"  game thread {mainTid}: {report.gameHot.cpuMsPerFrame:0.00} ms of CPU per frame; hottest functions (self / inclusive ms per frame):");
            foreach (var f in report.gameHot.self.Take(40)) Console.WriteLine($"    self {f.ms,7:0.000}  {f.s}");
            foreach (var f in report.gameHot.inclusive.Take(60)) Console.WriteLine($"    incl {f.ms,7:0.000}  {f.s}");
        }
        if (renderTid > 0)
        {
            report.renderHot = HotFunctions(samples.Where(s => s.Tid == renderTid), sym, interval, nFrames);
            Console.WriteLine($"  render thread {renderTid}: {report.renderHot.cpuMsPerFrame:0.00} ms of CPU per frame; hottest functions (self / inclusive ms per frame):");
            foreach (var f in report.renderHot.self.Take(25)) Console.WriteLine($"    self {f.ms,7:0.000}  {f.s}");
            foreach (var f in report.renderHot.inclusive.Take(25)) Console.WriteLine($"    incl {f.ms,7:0.000}  {f.s}");
        }

        var json = JsonSerializer.Serialize(report, new JsonSerializerOptions { IncludeFields = true, MaxDepth = 4096, DefaultIgnoreCondition = System.Text.Json.Serialization.JsonIgnoreCondition.WhenWritingNull });
        var summaryPath = Path.ChangeExtension(etlPath, ".summary.json");
        File.WriteAllText(summaryPath, JsonSerializer.Serialize(new { report.trace, report.created, report.stats, report.renderHot, report.gameHot, totals = Enumerable.Range(0, nb).ToDictionary(BucketName, k => report.totalsMs[k]) }, new JsonSerializerOptions { WriteIndented = true, IncludeFields = true }));

        using var res = typeof(Analyzer).Assembly.GetManifestResourceStream("report.html")!;
        var template = new StreamReader(res).ReadToEnd();
        File.WriteAllText(htmlPath, template.Replace("/*__DATA__*/null", json.Replace("</", "<\\/")));

        var st = report.stats;
        Console.WriteLine();
        Console.WriteLine($"  {st.avgFps} fps avg | 1% low {st.low1} | 0.1% low {st.low01} | median {st.p50} ms | p99 {st.p99} ms | max {st.max} ms");
        Console.WriteLine($"  main thread busy {st.mainBusyPct}% | Lua involved in {st.luaPct}% of wall time | {st.spikes} spikes (>{st.spikeThreshold} ms)");
        if (gcOut != null)
            foreach (var ph in gcOut.phases.Where(x => !x.phase.StartsWith("atomic.")))
                Console.WriteLine($"  GC {ph.phase}: {ph.count} timed calls, max {ph.maxMs:0.0} ms, {ph.spikeMs:0} of {ph.totalMs:0} ms in spike frames");
        if (luaOut != null)
            Console.WriteLine($"  Lua profiler: {luaOut.totalMs:0} ms sampled | GC {luaOut.gcMs:0} ms ({luaOut.gcPctSpike}% of it in spike frames) | JIT compile {luaOut.jitMs:0} ms | interpreted {luaOut.interpMs:0} ms");
        else
            Console.WriteLine("  Lua profiler: no samples (in-game module not loaded during the recording)");
        Console.WriteLine($"Report:  {htmlPath}");
        Console.WriteLine($"Summary: {summaryPath}");
        Console.WriteLine($"Analysis took {total.Elapsed.TotalSeconds:0.0}s");
    }

    /// <summary>
    /// LuaJIT profiler samples from gthruster64-ingame.dll: each callback stands for N ms in one VM
    /// state, with the Lua stack ("file:line;..."). GC and JIT-compile time per frame tell
    /// whether the collector's atomic phase is behind the spikes; the frame below hook.lua
    /// names the gamemode hook doing the work.
    /// </summary>
    static LuaOut LuaAnalysis(Capture cap, List<FrameOut> frames, List<double> boundaries, HashSet<int> spikes)
    {
        var ls = cap.LuaSamples.OrderBy(s => s.T).ToList();
        if (ls.Count == 0 || frames.Count == 0) return null;

        // stack order: hook.lua is called by the engine, so it sits near the root
        double posSum = 0; int posN = 0;
        var parsed = cap.LuaStacks.Select(s => s.Split(';', StringSplitOptions.RemoveEmptyEntries)).ToArray();
        foreach (var p in parsed)
            for (int i = 0; i < p.Length; i++)
                if (p[i].Contains("hook.lua")) { posSum += p.Length > 1 ? (double)i / (p.Length - 1) : 0; posN++; break; }
        if (posN > 0 && posSum / posN > 0.5) foreach (var p in parsed) Array.Reverse(p);
        // now root first

        static string State(byte vm) => (char)vm switch
        {
            'G' => "[garbage collector]", 'J' => "[JIT compiler]", 'C' => "[C function]",
            'I' => "[interpreted]", 'N' => "[JIT-compiled code]", _ => $"[{(char)vm}]",
        };
        static string Hook(string[] st)
        {
            // the innermost dispatcher (GMod's hook.lua, then a gamemode's own sh_hook.lua): the
            // frame it calls is the hook function doing the work
            for (int i = st.Length - 2; i >= 0; i--) if (st[i].Contains("hook.lua")) return st[i + 1];
            if (st.Length > 0 && st[^1].Contains("hook.lua")) return st[^1] + "  (in the dispatcher itself)";
            return st.Length > 0 ? st[0] : "(no Lua frame)";
        }

        var o = new LuaOut();
        var flame = new Flame(); var flameSpike = new Flame();
        var hooks = new Dictionary<string, double>(); var hooksSpike = new Dictionary<string, double>();
        var lines = new Dictionary<string, double>(); var linesSpike = new Dictionary<string, double>();
        int f = 0;
        var fl = new Dictionary<string, double>[frames.Count];
        foreach (var s in ls)
        {
            double ms = s.N; // "i1": one sample per ms
            while (f < frames.Count && s.T >= boundaries[f + 1]) f++;
            bool inFrames = f < frames.Count && s.T >= boundaries[0];
            bool spike = inFrames && spikes.Contains(f);
            var st = s.Stack >= 0 && s.Stack < parsed.Length ? parsed[s.Stack] : Array.Empty<string>();
            string state = State(s.Vm), leaf = st.Length > 0 ? st[^1] : state;
            string hook = Hook(st);
            // LuaJIT only delivers a sample when the VM next runs an instruction. Time the
            // engine spent outside Lua therefore arrives in the C state at the first line of
            // the next Lua function the engine calls (a one-frame stack). It is engine time,
            // not Lua work: keep it out of the hook and line rankings.
            if (s.Vm == 'C' && st.Length <= 1)
            {
                o.outsideMs += ms; o.samples++; o.totalMs += ms;
                continue;
            }

            o.samples++; o.totalMs += ms; o.luaMs += ms;
            switch ((char)s.Vm)
            {
                case 'G': o.gcMs += ms; if (spike) o.gcSpikeMs += ms; break;
                case 'J': o.jitMs += ms; break;
                case 'I': o.interpMs += ms; break;
                case 'N': o.nativeMs += ms; break;
                case 'C': o.cMs += ms; break;
            }
            var path = st.Append(state).ToArray();
            flame.Add(path, Cat.Lua, ms);
            hooks[hook] = hooks.GetValueOrDefault(hook) + ms;
            lines[leaf] = lines.GetValueOrDefault(leaf) + ms;
            if (spike)
            {
                flameSpike.Add(path, Cat.Lua, ms);
                hooksSpike[hook] = hooksSpike.GetValueOrDefault(hook) + ms;
                linesSpike[leaf] = linesSpike.GetValueOrDefault(leaf) + ms;
            }
            if (inFrames)
            {
                var fr = frames[f];
                fr.lprof += ms;
                if (s.Vm == 'G') fr.lgc += ms;
                if (s.Vm == 'J') fr.ljit += ms;
                var key = s.Vm is (byte)'G' or (byte)'J' ? state : $"{hook}  ›  {leaf}";
                (fl[f] ??= new())[key] = fl[f].GetValueOrDefault(key) + ms;
            }
        }
        for (int i = 0; i < frames.Count; i++)
            if (fl[i] != null)
                frames[i].lsites = fl[i].OrderByDescending(kv => kv.Value).Take(8).Select(kv => new SiteOut { s = kv.Key, ms = kv.Value }).ToArray();

        static SiteOut[] Top(Dictionary<string, double> d) =>
            d.OrderByDescending(kv => kv.Value).Take(40).Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(kv.Value, 1) }).ToArray();
        o.hooks = Top(hooks); o.hooksSpike = Top(hooksSpike); o.lines = Top(lines); o.linesSpike = Top(linesSpike);
        o.flame = flame.ToOut(0.0005);
        o.flameSpikes = flameSpike.Total > 0 ? flameSpike.ToOut(0.001) : null;
        o.gcPctSpike = o.gcMs > 0 ? Math.Round(o.gcSpikeMs / o.gcMs * 100, 1) : 0;
        int nSpike = spikes.Count, nNormal = frames.Count - nSpike;
        o.gcSpikePerFrame = nSpike > 0 ? Math.Round(o.gcSpikeMs / nSpike, 2) : 0;
        o.gcNormalPerFrame = nNormal > 0 ? Math.Round(frames.Where(x => !x.spike).Sum(x => x.lgc) / nNormal, 2) : 0;
        o.totalMs = Math.Round(o.totalMs, 1); o.luaMs = Math.Round(o.luaMs, 1); o.outsideMs = Math.Round(o.outsideMs, 1); o.gcMs = Math.Round(o.gcMs, 1); o.gcSpikeMs = Math.Round(o.gcSpikeMs, 1);
        return o;
    }

    /// <summary>GC calls timed inside the game (≥0.25 ms each): which phase, how long, and
    /// how much of it lands in spike frames.</summary>
    static GcOut GcAnalysis(Capture cap, List<FrameOut> frames, List<double> boundaries)
    {
        if (cap.GcEvents.Count == 0 || frames.Count == 0) return null;
        var byPhase = new Dictionary<string, GcPhaseOut>();
        var perFrame = new Dictionary<string, double>[frames.Count];
        int f = 0;
        foreach (var g in cap.GcEvents.OrderBy(x => x.T))
        {
            double start = g.T - g.Ms; // charge it to the frame it started in
            while (f < frames.Count && start >= boundaries[f + 1]) f++;
            bool inFrames = f < frames.Count && start >= boundaries[0];
            if (!byPhase.TryGetValue(g.Phase, out var ph)) byPhase[g.Phase] = ph = new GcPhaseOut { phase = g.Phase };
            ph.count++; ph.totalMs += g.Ms; ph.maxMs = Math.Max(ph.maxMs, g.Ms);
            if (inFrames && frames[f].spike) ph.spikeMs += g.Ms;
            if (inFrames) (perFrame[f] ??= new())[g.Phase] = perFrame[f].GetValueOrDefault(g.Phase) + g.Ms;
        }
        for (int i = 0; i < frames.Count; i++)
            if (perFrame[i] != null)
                frames[i].gcp = perFrame[i].OrderBy(kv => kv.Key).Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(kv.Value, 2) }).ToArray();
        foreach (var ph in byPhase.Values) { ph.totalMs = Math.Round(ph.totalMs, 1); ph.maxMs = Math.Round(ph.maxMs, 2); ph.spikeMs = Math.Round(ph.spikeMs, 1); }
        var heaps = cap.GcEvents.Where(x => x.Heap > 0).Select(x => x.Heap / 1048576.0).ToArray();
        return new GcOut
        {
            phases = byPhase.Values.OrderBy(x => x.phase.StartsWith("atomic.") ? 1 : 0).ThenByDescending(x => x.totalMs).ToArray(),
            heapMinMb = heaps.Length > 0 ? Math.Round(heaps.Min(), 1) : 0,
            heapMaxMb = heaps.Length > 0 ? Math.Round(heaps.Max(), 1) : 0,
            strings = cap.GcEvents.Count > 0 ? cap.GcEvents.Max(x => x.Strings) : 0,
        };
    }

    /// <summary>Per-frame CPU of a thread's samples by function: self (leaf) and inclusive (on the stack once).</summary>
    internal static HotOut HotFunctions(IEnumerable<Sample> samples, Symbolizer sym, double interval, int nFrames)
    {
        var self = new Dictionary<string, int>(); var incl = new Dictionary<string, int>();
        var seen = new HashSet<string>(); int n = 0;
        foreach (var s in samples)
        {
            var fr = sym.Stack(s.Stack).Frames;
            n++;
            if (fr == null || fr.Length == 0) continue;
            self[fr[^1]] = self.GetValueOrDefault(fr[^1]) + 1;
            seen.Clear();
            foreach (var f in fr) if (seen.Add(f)) incl[f] = incl.GetValueOrDefault(f) + 1;
        }
        double per = interval / Math.Max(1, nFrames);
        SiteOut[] Top(Dictionary<string, int> d) => d.OrderByDescending(kv => kv.Value).Take(60).Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(kv.Value * per, 3) }).ToArray();
        return new HotOut { cpuMsPerFrame = Math.Round(n * per, 2), self = Top(self), inclusive = Top(incl) };
    }

    static (int cat, string site, string waker) ClassifyWait(Symbolizer sym, int stack, double a, double b, int reason, int state,
        List<FileOp> mainFiles, List<Ready> mainReadies, int pid)
    {
        var info = sym.Stack(stack);
        string site = info.Site;

        // who woke us: last ReadyThread for the main thread inside the interval
        string waker = null; int wakerCat = -1;
        int lo = LowerBound(mainReadies, b + 0.001) - 1;
        if (lo >= 0 && mainReadies[lo].T >= a)
        {
            var r = mainReadies[lo];
            var wi = sym.Stack(r.Stack);
            wakerCat = wi.Owner;
            waker = r.ReadierPid == pid ? $"thread {r.ReadierTid} ({wi.Site})"
                  : r.ReadierPid <= 0 ? $"interrupt/DPC ({wi.Site})"
                  : $"pid {r.ReadierPid} ({wi.Site})";
        }

        const int Ready = 1, DeferredReady = 7, DelayExecution = 4, WrPreempted = 32, WrDispatchInt = 31, PageIn = 2, WrPageIn = 9;
        if (state == Ready || state == DeferredReady || reason == WrPreempted || reason == WrDispatchInt)
            return (Cat.WPreempt, site, null);
        if (reason == DelayExecution || site.EndsWith("!Sleep") || site.EndsWith("!SleepEx"))
            return (Cat.WSleep, site, null);
        if (info.HasDriver || info.HasPresentPath) return (Cat.WGpu, site, waker);
        if (reason == PageIn || reason == WrPageIn) return (Cat.WFile, site + " [page fault]", waker);
        int fl = LowerBound(mainFiles, a - 0.25);
        if (fl < mainFiles.Count && mainFiles[fl].T <= b) return (Cat.WFile, site, waker);
        if (wakerCat == Cat.Render) return (Cat.WRender, site, waker);
        if (wakerCat == Cat.Driver) return (Cat.WGpu, site, waker);
        if (waker != null) return (Cat.WSync, site, waker);
        return (Cat.WOther, site, null);
    }

    static int LowerBound(List<Ready> l, double t)
    {
        int lo = 0, hi = l.Count;
        while (lo < hi) { int m = (lo + hi) >> 1; if (l[m].T < t) lo = m + 1; else hi = m; }
        return lo;
    }
    static int LowerBound(List<FileOp> l, double t)
    {
        int lo = 0, hi = l.Count;
        while (lo < hi) { int m = (lo + hi) >> 1; if (l[m].T < t) lo = m + 1; else hi = m; }
        return lo;
    }

    static string ShortPath(string p)
    {
        if (string.IsNullOrEmpty(p)) return "?";
        int i = p.IndexOf("GarrysMod", StringComparison.OrdinalIgnoreCase);
        if (i >= 0 && i + 10 < p.Length) return p[(i + 10)..];
        return p.Length > 90 ? "…" + p[^89..] : p;
    }
}

/// <summary>Turns call-stack indexes into module/category/name info, cached.</summary>
sealed class Symbolizer
{
    public sealed class StackInfo
    {
        public int Owner;           // category of the first non-system frame
        public string Site;         // module!function of that frame
        public bool TouchesLua;     // any frame in lua_shared or JIT code
        public bool HasDriver;
        public bool HasPresentPath; // d3d9/dxgi/shaderapi present or lock on the stack
        public string[] Frames;     // root -> leaf labels
        public int[] FrameCats;     // category per frame
    }

    const ulong KernelBase = 0xFFFF800000000000UL;
    readonly Capture cap;
    readonly ModInfo[] userMods, kernelMods;
    StackInfo[] infos;
    readonly ConcurrentDictionary<ulong, (string label, string mod, int cat)> addrs = new();
    static readonly ConcurrentDictionary<string, string> paths = new(StringComparer.OrdinalIgnoreCase);
    static readonly StackInfo Empty = new() { Owner = Cat.Other, Site = "[no stack]", Frames = new[] { "[no stack]" }, FrameCats = new[] { Cat.Other } };

    public Symbolizer(Capture cap)
    {
        this.cap = cap;
        userMods = cap.Modules.OrderBy(m => m.Base).ToArray();
        kernelMods = cap.KernelModules.OrderBy(m => m.Base).ToArray();
    }

    /// <summary>Names every interned stack, in parallel.</summary>
    public void Precompute()
    {
        var arr = new StackInfo[cap.Stacks.Count];
        Parallel.For(0, arr.Length, i => arr[i] = Build(cap.Stacks[i]));
        infos = arr;
    }

    static ModInfo? Find(ModInfo[] mods, ulong a)
    {
        int lo = 0, hi = mods.Length - 1;
        while (lo <= hi)
        {
            int m = (lo + hi) >> 1;
            if (a < mods[m].Base) hi = m - 1;
            else if (a >= mods[m].End) lo = m + 1;
            else return mods[m];
        }
        return null;
    }

    /// <summary>Kernel-style image paths to drive paths so the DLL can be read.</summary>
    static string Resolve(string p) => string.IsNullOrEmpty(p) ? p : paths.GetOrAdd(p, raw =>
    {
        if (File.Exists(raw)) return raw;
        if (raw.StartsWith(@"\SystemRoot\", StringComparison.OrdinalIgnoreCase))
            return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), raw[12..]);
        if (raw.StartsWith(@"\Device\", StringComparison.OrdinalIgnoreCase))
        {
            int i = raw.IndexOf('\\', 8);
            if (i > 0)
                foreach (var d in DriveInfo.GetDrives())
                {
                    var c = Path.Combine(d.RootDirectory.FullName, raw[(i + 1)..]);
                    if (File.Exists(c)) return c;
                }
        }
        if (raw.StartsWith(@"\??\")) return raw[4..];
        return raw;
    });

    (string label, string mod, int cat) Addr(ulong a) => addrs.GetOrAdd(a, addr =>
    {
        bool kernel = addr >= KernelBase;
        var m = Find(kernel ? kernelMods : userMods, addr);
        if (m == null) return kernel ? ("[kernel]", "ntoskrnl", Cat.Kernel) : ("[JIT / unknown code]", "", Cat.LuaJit);
        var path = Resolve(m.Value.Path);
        var mod = (Path.GetFileNameWithoutExtension(path) ?? "?").ToLowerInvariant();
        var name = PeSymbols.For(path).Name((uint)(addr - m.Value.Base));
        // LuaJIT's buildvm emits the whole bytecode interpreter as the first, single
        // 16 KB unwind range of lua_shared (0x1000-0x4FF0 in the 2.1.0-beta3 build).
        if (mod == "lua_shared" && name == "sub_1000") name = "lj_vm[bytecode interpreter]";
        return ($"{mod}!{name}", mod, kernel ? Cat.Kernel : Cat.ForModule(mod, path));
    });

    public StackInfo Stack(int idx) => idx < 0 || infos == null || idx >= infos.Length ? Empty : infos[idx];

    StackInfo Build(ulong[] addrsLeafFirst)
    {
        var frames = new List<(string label, string mod, int cat)>(addrsLeafFirst.Length);
        foreach (var a in addrsLeafFirst.Take(256)) frames.Add(Addr(a));
        if (frames.Count == 0) return Empty;
        StackInfo info;
        // frames[0] is the leaf
        info = new StackInfo { Owner = frames.Count > 0 ? frames[0].cat : Cat.Other, Site = frames.Count > 0 ? frames[0].label : "?" };
        foreach (var f in frames)
        {
            if (!Cat.Passthrough(f.cat)) { info.Owner = f.cat; info.Site = f.label; break; }
        }
        foreach (var f in frames)
        {
            if (f.cat == Cat.Lua || f.cat == Cat.LuaJit) info.TouchesLua = true;
            if (f.cat == Cat.Driver) info.HasDriver = true;
            if (f.mod is "d3d9" or "dxgi" or "shaderapidx9" or "d3d9on12" or "dxvk_d3d9") info.HasPresentPath = true;
        }
        frames.Reverse();
        info.Frames = frames.Select(f => f.label).ToArray();
        info.FrameCats = frames.Select(f => f.cat).ToArray();
        return info;
    }
}

sealed class Flame
{
    sealed class Node { public Dictionary<string, Node> Kids = new(); public double Ms; public int Cat = GThruster64.Cat.Other; }
    readonly Node root = new();
    public double Total => root.Ms;

    public void Add(IReadOnlyList<string> frames, int cat, double ms)
    {
        var n = root; n.Ms += ms;
        foreach (var f in frames)
        {
            if (!n.Kids.TryGetValue(f, out var k)) n.Kids[f] = k = new Node { Cat = cat };
            k.Ms += ms; n = k;
        }
    }

    public void Add(Symbolizer.StackInfo s, double ms)
    {
        var n = root; n.Ms += ms;
        for (int i = 0; i < s.Frames.Length; i++)
        {
            var f = s.Frames[i];
            if (!n.Kids.TryGetValue(f, out var k)) n.Kids[f] = k = new Node { Cat = s.FrameCats[i] };
            k.Ms += ms; n = k;
        }
    }

    public FlameOut ToOut(double minFrac) => Out("all", root, root.Ms * minFrac);

    static FlameOut Out(string name, Node n, double min) => new()
    {
        n = name,
        v = Math.Round(n.Ms, 2),
        k = n.Cat,
        c = n.Kids.Where(k => k.Value.Ms >= min).OrderByDescending(k => k.Value.Ms)
            .Select(k => Out(k.Key, k.Value, min)).ToArray() is { Length: > 0 } a ? a : null,
    };
}

// ---- JSON shapes (short names keep the embedded report small) -------------------------
sealed class ReportOut
{
    public string tool, trace, created, process, frameSource;
    public int mainTid, renderTid;
    public double sampleMs;
    public string[] cpuCats, waitCats;
    public StatsOut stats;
    public double[] totalsMs, baselineMs;
    public List<FrameOut> frames;
    public MarkerOut[] markers;
    public ThreadOut[] threads;
    public FlameOut flame, flameSpikes;
    public LuaOut lua;
    public GcOut gc;
    public string[] diag;
    public HotOut renderHot, gameHot;
    public SiteOut[] stages;    // the in-game profiler's report: telemetry averages per frame
    public string[] notes;
}
sealed class GcOut { public GcPhaseOut[] phases; public double heapMinMb, heapMaxMb; public int strings; }
sealed class GcPhaseOut { public string phase; public int count; public double totalMs, maxMs, spikeMs; }
sealed class LuaOut
{
    public double totalMs, luaMs, outsideMs, gcMs, jitMs, interpMs, nativeMs, cMs, gcPctSpike, gcSpikeMs, gcNormalPerFrame, gcSpikePerFrame;
    public int samples;
    public SiteOut[] hooks, hooksSpike, lines, linesSpike;
    public FlameOut flame, flameSpikes;
}
sealed class StatsOut { public double seconds, avgFps, low1, low01, p50, p95, p99, max, spikeThreshold, mainBusyPct, luaPct; public int frames, spikes; }
sealed class FrameOut { public double t, d, lua, lgc, ljit, lprof; public SiteOut[] lsites, gcp; public int n; public double[] c, w; public SiteOut[] sites, waits; public FileOut[] files; public bool spike; public string cause; public double excess; }
sealed class SiteOut { public string s; public double ms; }
sealed class FileOut { public string f; public double kb, diskMs; public bool main, disk; }
sealed class MarkerOut { public double t; public int frame; }
sealed class HotOut { public double cpuMsPerFrame; public SiteOut[] self, inclusive; }
sealed class ThreadOut { public int tid; public bool main; public string name, cat, site; public double cpuMs, util; }
sealed class FlameOut { public string n; public double v; public int k; public FlameOut[] c; }
