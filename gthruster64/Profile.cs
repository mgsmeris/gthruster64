using System.Diagnostics;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Text.Json;

namespace GThruster64;

// Mirror of native\profiler.h: the in-game module's CPU sampler (game and render thread stacks,
// no ETW, no admin). The companion asks for samples while an F10 benchmark runs and writes the
// HTML report from them. Change both together; sizes are checked by selftest-telemetry.
static class Pf
{
    public const uint Magic = 0x46525047;      // "GPRF"
    public const uint Version = 1;
    public const int SampleCapacity = 8192;
    public const int MaxFrames = 64;
    public const long KeepAliveMs = 3000;
    public const uint RoleGame = 0, RoleRender = 1;
    public const uint FlagTruncated = 1;

    public static unsafe readonly int SamplesOffset = sizeof(PfHeader);
    public static unsafe readonly int BlockSize = SamplesOffset + SampleCapacity * sizeof(PfSample);

    public static string BlockName(int pid) => $"Local\\GThruster64Profile.{pid}";
    public static string WakeName(int pid) => $"Local\\GThruster64ProfileWake.{pid}";
}

/// <summary>profiler::Sample: pc[0] is the leaf.</summary>
[StructLayout(LayoutKind.Sequential, Pack = 8)]
unsafe struct PfSample
{
    public long Seq;
    public long Qpc;
    public uint Role, Tid, Depth, Flags;
    public fixed ulong Pc[64];
}

/// <summary>profiler::Header.</summary>
[StructLayout(LayoutKind.Sequential, Pack = 8)]
struct PfHeader
{
    public uint Magic, Version, SampleCapacity, MaxFrames;
    public long QpcFrequency;
    public uint ProcessId, IntervalUs;
    public int Request, Active;
    public long KeepAliveMs;
    public uint GameTid, RenderTid;
    public long SampleCount;
    public long SuspendedTicks, WorkTicks;
    public long SamplesTaken, SamplesFailed;
}

/// <summary>Stacks interned as they arrive: a recording keeps one copy of each distinct stack.</summary>
sealed class StackTable
{
    sealed class Cmp : IEqualityComparer<ulong[]>
    {
        public bool Equals(ulong[] a, ulong[] b) => a.AsSpan().SequenceEqual(b);
        public int GetHashCode(ulong[] a) { var h = new HashCode(); foreach (var x in a) h.Add(x); return h.ToHashCode(); }
    }
    readonly Dictionary<ulong[], int> index = new(new Cmp());
    public readonly List<ulong[]> Stacks = new();
    public int Intern(ulong[] s)
    {
        if (index.TryGetValue(s, out var i)) return i;
        index[s] = i = Stacks.Count; Stacks.Add(s);
        return i;
    }
}

/// <summary>One sample: when (QPC), which thread, and its interned stack (leaf first).</summary>
record struct ProfSample(long Qpc, uint Role, uint Tid, int Stack, bool Truncated);

/// <summary>A recording's samples plus the sampler's own cost.</summary>
sealed class ProfileData
{
    public readonly StackTable Table = new();
    public readonly List<ProfSample> Samples = new();
    public long Taken, Failed, SuspendedTicks, WorkTicks, QpcFrequency;
    public uint GameTid, RenderTid;
    public long Lost, Torn;

    public void Add(long qpc, uint role, uint tid, ulong[] stack, bool truncated) =>
        Samples.Add(new ProfSample(qpc, role, tid, Table.Intern(stack), truncated));

    public double SuspendedUsPerSample => Taken > 0 && QpcFrequency > 0 ? SuspendedTicks * 1e6 / QpcFrequency / Taken : 0;
    public double WorkUsPerSample => Taken > 0 && QpcFrequency > 0 ? WorkTicks * 1e6 / QpcFrequency / Taken : 0;
}

/// <summary>
/// Opens Local\GThruster64Profile.&lt;pid&gt; read-write: Start asks the module's sampler to run,
/// Poll keeps it alive and collects the new samples (telemetry.h's ring rules), Stop ends it.
/// </summary>
sealed unsafe class ProfileReader : IDisposable
{
    readonly MemoryMappedFile mmf;
    readonly MemoryMappedViewAccessor view;
    readonly PfHeader* h;
    readonly PfSample* samples;
    readonly EventWaitHandle wake;
    long next;
    long taken0, failed0, susp0, work0;
    public readonly int Pid;

    ProfileReader(int pid, MemoryMappedFile m, MemoryMappedViewAccessor v, EventWaitHandle w)
    {
        Pid = pid; mmf = m; view = v; wake = w;
        byte* p = null;
        view.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
        p += view.PointerOffset;
        h = (PfHeader*)p;
        samples = (PfSample*)(p + Pf.SamplesOffset);
    }

    public static ProfileReader Open(int pid, out string why)
    {
        MemoryMappedFile m = null; MemoryMappedViewAccessor v = null; EventWaitHandle w = null;
        try
        {
            m = MemoryMappedFile.OpenExisting(Pf.BlockName(pid), MemoryMappedFileRights.ReadWrite);
            v = m.CreateViewAccessor(0, 0, MemoryMappedFileAccess.ReadWrite);
            if (v.Capacity < Pf.BlockSize) throw new InvalidDataException($"profile block too small ({v.Capacity} < {Pf.BlockSize})");
            w = EventWaitHandle.OpenExisting(Pf.WakeName(pid));
            var r = new ProfileReader(pid, m, v, w);
            uint magic = Volatile.Read(ref r.h->Magic);
            if (magic != Pf.Magic || r.h->Version != Pf.Version || r.h->SampleCapacity != Pf.SampleCapacity || r.h->MaxFrames != Pf.MaxFrames)
            { why = $"profile block version {r.h->Version}, this tool reads {Pf.Version}"; r.Dispose(); return null; }
            why = null;
            return r;
        }
        catch (FileNotFoundException) { why = "no profiler (an older module)"; }
        catch (WaitHandleCannotBeOpenedException) { why = "no profiler (an older module)"; }
        catch (Exception ex) { why = ex.Message; }
        w?.Dispose(); v?.Dispose(); m?.Dispose();
        return null;
    }

    public long QpcFrequency => h->QpcFrequency;
    public bool Active => Volatile.Read(ref h->Active) != 0;
    public long SampleCount => Volatile.Read(ref h->SampleCount);

    /// <summary>Asks the module to sample from now on (interval in microseconds, 0: 1 ms).</summary>
    public void Start(uint intervalUs = 0)
    {
        next = SampleCount;
        taken0 = h->SamplesTaken; failed0 = h->SamplesFailed; susp0 = h->SuspendedTicks; work0 = h->WorkTicks;
        h->IntervalUs = intervalUs;
        Volatile.Write(ref h->KeepAliveMs, Environment.TickCount64);
        Volatile.Write(ref h->Request, 1);
        wake.Set();
    }

    public void Stop() => Volatile.Write(ref h->Request, 0);

    /// <summary>Keeps the sampler alive and appends the samples written since the last call.</summary>
    public int Poll(ProfileData into)
    {
        if (Volatile.Read(ref h->Request) == 1) Volatile.Write(ref h->KeepAliveMs, Environment.TickCount64);
        long count = SampleCount;
        if (count < next) next = count;
        long first = Math.Max(next, count - Pf.SampleCapacity);
        into.Lost += first - next;
        int n = 0;
        var pcs = new ulong[Pf.MaxFrames];
        for (long i = first; i < count; i++)
        {
            var slot = samples + (int)(i % Pf.SampleCapacity);
            long s1 = Volatile.Read(ref slot->Seq);
            long qpc = slot->Qpc; uint role = slot->Role, tid = slot->Tid, depth = Math.Min(slot->Depth, (uint)Pf.MaxFrames), flags = slot->Flags;
            for (int k = 0; k < depth; k++) pcs[k] = slot->Pc[k];
            Interlocked.MemoryBarrier();
            long s2 = Volatile.Read(ref slot->Seq);
            long c2 = Volatile.Read(ref h->SampleCount);
            if (s1 != i || s2 != i || c2 - Pf.SampleCapacity >= i) { into.Torn++; continue; }
            into.Add(qpc, role, tid, pcs.AsSpan(0, (int)depth).ToArray(), (flags & Pf.FlagTruncated) != 0);
            n++;
        }
        next = count;
        into.QpcFrequency = h->QpcFrequency;
        into.GameTid = h->GameTid; into.RenderTid = h->RenderTid;
        into.Taken = h->SamplesTaken - taken0; into.Failed = h->SamplesFailed - failed0;
        into.SuspendedTicks = h->SuspendedTicks - susp0; into.WorkTicks = h->WorkTicks - work0;
        return n;
    }

    public void Dispose()
    {
        try { view.SafeMemoryMappedViewHandle.ReleasePointer(); } catch { }
        view.Dispose(); mmf.Dispose(); wake.Dispose();
    }
}

/// <summary>Creates a profile block the way the module does and writes samples to it (tests only).</summary>
sealed unsafe class ProfileWriter : IDisposable
{
    readonly MemoryMappedFile mmf;
    readonly MemoryMappedViewAccessor view;
    readonly PfHeader* h;
    readonly PfSample* samples;
    readonly EventWaitHandle wake;

    public ProfileWriter(int pid)
    {
        mmf = MemoryMappedFile.CreateNew(Pf.BlockName(pid), Pf.BlockSize);
        view = mmf.CreateViewAccessor(0, 0, MemoryMappedFileAccess.ReadWrite);
        wake = new EventWaitHandle(false, EventResetMode.AutoReset, Pf.WakeName(pid));
        byte* p = null;
        view.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
        p += view.PointerOffset;
        h = (PfHeader*)p;
        samples = (PfSample*)(p + Pf.SamplesOffset);
        h->Version = Pf.Version; h->SampleCapacity = Pf.SampleCapacity; h->MaxFrames = Pf.MaxFrames;
        h->QpcFrequency = Stopwatch.Frequency; h->ProcessId = (uint)pid;
        Volatile.Write(ref h->Magic, Pf.Magic);
    }

    public bool Requested => Volatile.Read(ref h->Request) == 1;
    public long KeepAlive => Volatile.Read(ref h->KeepAliveMs);
    public bool WaitWake(int ms) => wake.WaitOne(ms);

    public void Write(uint role, uint tid, long qpc, ReadOnlySpan<ulong> pcs, long suspendedTicks = 10, long workTicks = 20)
    {
        long i = h->SampleCount;
        var s = samples + (int)(i % Pf.SampleCapacity);
        Volatile.Write(ref s->Seq, -1);
        s->Qpc = qpc; s->Role = role; s->Tid = tid; s->Flags = 0;
        int d = Math.Min(pcs.Length, Pf.MaxFrames);
        s->Depth = (uint)d;
        for (int k = 0; k < d; k++) s->Pc[k] = pcs[k];
        Volatile.Write(ref s->Seq, i);
        Volatile.Write(ref h->SampleCount, i + 1);
        h->SamplesTaken++; h->SuspendedTicks += suspendedTicks; h->WorkTicks += workTicks;
        if (role == Pf.RoleGame) h->GameTid = tid; else h->RenderTid = tid;
    }

    public void Dispose()
    {
        try { view.SafeMemoryMappedViewHandle.ReleasePointer(); } catch { }
        view.Dispose(); mmf.Dispose(); wake.Dispose();
    }
}

/// <summary>
/// The HTML report of an F10 recording: the telemetry frames as the frame timeline, each frame
/// split by what the game thread's stack samples show (CPU by module category, or waiting and on
/// what), the flame graph of the game thread, and the hottest functions of the game and render
/// threads (self and inclusive, named from PDBs beside the modules, else exports and .pdata).
/// Uses Analyzer's report.html template and data shapes.
/// </summary>
static class ProfileReport
{
    /// <summary>The loaded modules of a process (the reader lists them; the module does not publish them).</summary>
    public static List<ModInfo> Modules(int pid)
    {
        var list = new List<ModInfo>();
        try
        {
            using var p = Process.GetProcessById(pid);
            foreach (ProcessModule m in p.Modules)
                list.Add(new ModInfo((ulong)m.BaseAddress, (ulong)m.BaseAddress + (ulong)m.ModuleMemorySize, m.FileName));
        }
        catch { }
        return list;
    }

    // a leaf in one of these is a thread blocked in the kernel, not running
    static readonly string[] WaitLeaves =
    {
        "!NtWaitFor", "!NtDelayExecution", "!NtRemoveIoCompletion", "!NtSignalAndWaitFor", "!NtYieldExecution",
        "!NtUserMsgWaitForMultipleObjects", "!NtUserWaitMessage", "!NtUserGetMessage", "!NtAlertThreadByThreadId",
        "!NtGdiDdDDIWaitFor", "!NtReadFile", "!NtWriteFile", "!NtCreateFile", "!NtOpenFile", "!NtQueryAttributesFile",
        "!NtQueryFullAttributesFile", "!NtQueryDirectoryFile", "!NtFlushBuffersFile", "!NtDeviceIoControlFile",
    };

    /// <summary>-1: running (a CPU category from the stack); else the Cat.W* wait it is in.</summary>
    public static int WaitKind(Symbolizer.StackInfo s)
    {
        if (s.Frames == null || s.Frames.Length == 0) return -1;
        string leaf = s.Frames[^1];
        if (!WaitLeaves.Any(leaf.Contains)) return -1;
        if (leaf.Contains("!NtDelayExecution") || leaf.Contains("!NtYieldExecution")) return Cat.WSleep;
        if (leaf.EndsWith("File") || leaf.Contains("!NtQueryAttributesFile") || leaf.Contains("!NtQueryFullAttributesFile")) return Cat.WFile;
        if (s.HasDriver || s.HasPresentPath || leaf.Contains("!NtGdiDdDDI")) return Cat.WGpu;
        if (Array.IndexOf(s.FrameCats, Cat.Render) >= 0) return Cat.WRender;
        return Cat.WSync;
    }

    public static string Write(string htmlPath, string name, IReadOnlyList<TmFrame> frames, IReadOnlyList<TmEvent> events,
        ProfileData prof, List<ModInfo> modules, TmState state, double qpcFrequency, BenchResult bench)
    {
        var report = Build(name, frames, events, prof, modules, state, qpcFrequency, bench, out _);
        var json = JsonSerializer.Serialize(report, new JsonSerializerOptions { IncludeFields = true, MaxDepth = 4096, DefaultIgnoreCondition = System.Text.Json.Serialization.JsonIgnoreCondition.WhenWritingNull });
        using var res = typeof(Analyzer).Assembly.GetManifestResourceStream("report.html")
            ?? throw new InvalidOperationException("report.html is not embedded in this build");
        var template = new StreamReader(res).ReadToEnd();
        var html = template.Replace("/*__DATA__*/null", json.Replace("</", "<\\/"));
        int end = html.LastIndexOf("</main>", StringComparison.Ordinal);
        if (end >= 0) html = html[..end] + ExtraSections + html[end..];
        end = html.LastIndexOf("</body>", StringComparison.Ordinal);
        if (end >= 0) html = html[..end] + ExtraScript + html[end..];
        Directory.CreateDirectory(Path.GetDirectoryName(Path.GetFullPath(htmlPath))!);
        File.WriteAllText(htmlPath, html);
        return htmlPath;
    }

    internal static ReportOut Build(string name, IReadOnlyList<TmFrame> tmFrames, IReadOnlyList<TmEvent> events,
        ProfileData prof, List<ModInfo> modules, TmState state, double qpcFrequency, BenchResult bench, out Symbolizer symbols)
    {
        if (tmFrames.Count < 2) throw new InvalidOperationException("too few frames for a report");
        double toMs = 1000.0 / (qpcFrequency > 0 ? qpcFrequency : Stopwatch.Frequency);
        long q0 = tmFrames[0].QpcEnd - (long)(tmFrames[0].FrameMs / toMs);
        double T(long qpc) => (qpc - q0) * toMs;

        // symbols: the samples' stacks, named through Analyzer's symbolizer
        var cap = new Capture { ProcessName = "gmod", Pid = state != null ? (int)state.ProcessId : 0, Modules = modules ?? new() };
        prof ??= new ProfileData();
        cap.Stacks = prof.Table.Stacks;
        var sym = symbols = new Symbolizer(cap);
        sym.Precompute();

        var game = prof.Samples.Where(s => s.Role == Pf.RoleGame).OrderBy(s => s.Qpc).ToList();
        var render = prof.Samples.Where(s => s.Role == Pf.RoleRender).OrderBy(s => s.Qpc).ToList();
        double spanMs = T(tmFrames[^1].QpcEnd);
        double gameInterval = game.Count > 1 ? (T(game[^1].Qpc) - T(game[0].Qpc)) / (game.Count - 1) : 1.0;
        double renderInterval = render.Count > 1 ? (T(render[^1].Qpc) - T(render[0].Qpc)) / (render.Count - 1) : 1.0;

        // ---- frames
        int nFrames = tmFrames.Count;
        var frames = new List<FrameOut>(nFrames);
        var flameAll = new Flame(); var flameSpike = new Flame();
        var ranges = new (int a, int b)[nFrames];
        int si = 0;
        for (int f = 0; f < nFrames; f++)
        {
            var tf = tmFrames[f];
            double b = T(tf.QpcEnd), d = tf.FrameMs, a = b - d;
            var cpu = new double[Cat.Cpu.Length];
            var wait = new double[Cat.Wait.Length];
            var sites = new Dictionary<string, int>(); var waitSites = new Dictionary<string, int>();
            int n = 0, luaHits = 0, cpuN = 0;
            var counts = new int[Cat.Cpu.Length]; var wcounts = new int[Cat.Wait.Length];
            while (si < game.Count && T(game[si].Qpc) < a) si++;
            int start = si;
            while (si < game.Count && T(game[si].Qpc) < b)
            {
                var info = sym.Stack(game[si].Stack);
                int wk = WaitKind(info);
                if (wk >= 0) { wcounts[wk]++; waitSites[info.Site] = waitSites.GetValueOrDefault(info.Site) + 1; }
                else { counts[info.Owner]++; sites[info.Site] = sites.GetValueOrDefault(info.Site) + 1; cpuN++; if (info.TouchesLua) luaHits++; }
                n++; si++;
            }
            ranges[f] = (start, si);
            if (n == 0) cpu[Cat.Unsampled] = d;
            else
            {
                for (int c = 0; c < counts.Length; c++) cpu[c] = d * counts[c] / n;
                for (int c = 0; c < wcounts.Length; c++) wait[c] = d * wcounts[c] / n;
            }
            frames.Add(new FrameOut
            {
                t = Math.Round(a, 3), d = Math.Round(d, 3),
                c = cpu.Select(x => Math.Round(x, 3)).ToArray(), w = wait.Select(x => Math.Round(x, 3)).ToArray(),
                lua = Math.Round(n == 0 ? 0 : d * luaHits / n, 3), n = n,
                sites = sites.OrderByDescending(kv => kv.Value).Take(8).Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(d * kv.Value / n, 3) }).ToArray(),
                waits = waitSites.OrderByDescending(kv => kv.Value).Take(6).Select(kv => new SiteOut { s = kv.Key, ms = Math.Round(d * kv.Value / n, 3) }).ToArray(),
            });
        }

        // ---- statistics and spikes (as Analyzer)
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
            frames[i].spike = true; frames[i].cause = BucketName(best); frames[i].excess = Math.Round(bestEx, 2);
            var (sa, sb) = ranges[i];
            for (int s = sa; s < sb; s++) { var info = sym.Stack(game[s].Stack); if (WaitKind(info) < 0) flameSpike.Add(info, gameInterval); }
        }
        var gameCpu = game.Where(s => WaitKind(sym.Stack(s.Stack)) < 0).ToList();
        var renderCpu = render.Where(s => WaitKind(sym.Stack(s.Stack)) < 0).ToList();
        foreach (var s in gameCpu) flameAll.Add(sym.Stack(s.Stack), gameInterval);
        var totals = new double[nb];
        foreach (var fr in frames) { var bk = Buckets(fr); for (int k = 0; k < nb; k++) totals[k] += bk[k]; }
        double capture = frames[^1].t + frames[^1].d - frames[0].t;
        var worst1 = durs.Skip((int)(durs.Length * 0.99)).ToArray();
        var worst01 = durs.Skip((int)(durs.Length * 0.999)).ToArray();

        // ---- threads
        ThreadOut ThreadRow(List<ProfSample> all, List<ProfSample> cpuOnly, double interval, bool main, string label)
        {
            var owners = new int[Cat.Cpu.Length]; var siteCounts = new Dictionary<string, int>();
            foreach (var s in cpuOnly) { var info = sym.Stack(s.Stack); owners[info.Owner]++; siteCounts[info.Site] = siteCounts.GetValueOrDefault(info.Site) + 1; }
            int top = Array.IndexOf(owners, owners.Max());
            return new ThreadOut
            {
                tid = (int)(all.Count > 0 ? all[0].Tid : 0), main = main, name = label,
                cpuMs = Math.Round(cpuOnly.Count * interval, 1), util = Math.Round(cpuOnly.Count * interval / Math.Max(1, capture) * 100, 1),
                cat = cpuOnly.Count > 0 ? Cat.Cpu[top] : "", site = siteCounts.Count > 0 ? siteCounts.OrderByDescending(kv => kv.Value).First().Key : "",
            };
        }
        var threads = new List<ThreadOut>();
        if (game.Count > 0) threads.Add(ThreadRow(game, gameCpu, gameInterval, true, "game thread"));
        if (render.Count > 0) threads.Add(ThreadRow(render, renderCpu, renderInterval, false, "render thread (presents frames)"));

        var markers = events.Where(e => e.Kind == Tm.EventMarker).Select(e =>
        {
            double t = T(e.Qpc);
            int best = -1; double bestD = 0;
            for (int i = 0; i < nFrames; i++)
            {
                if (frames[i].t < t - 1500 || frames[i].t > t + 150) continue;
                if (frames[i].d > bestD) { bestD = frames[i].d; best = i; }
            }
            return new MarkerOut { t = Math.Round(t, 1), frame = best };
        }).ToArray();

        // telemetry stages: what the module measured per frame, averaged over the recording
        var stages = Bench.Fields.Select(fl => new SiteOut { s = fl.Name, ms = Math.Round(tmFrames.Average(fl.Get), 3) }).ToArray();
        int truncated = prof.Samples.Count(s => s.Truncated);
        var notes = new List<string>
        {
            $"samples: {game.Count:N0} game thread, {render.Count:N0} render thread (every {gameInterval:0.###} ms)",
            $"sampler cost per sample: thread suspended {prof.SuspendedUsPerSample:0.0} us, whole sample {prof.WorkUsPerSample:0.0} us ({prof.Taken:N0} taken, {prof.Failed:N0} failed, {prof.Lost:N0} lost, {prof.Torn:N0} torn)",
            $"stacks ending at code without unwind information (LuaJIT traces): {truncated:N0}",
            render.Count == 0 ? "render thread: not known (the stock D3D9 renderer; the D3D12 shader API names it), game thread only" : $"render thread: {render[0].Tid}",
        };

        var report = new ReportOut
        {
            tool = "gthruster64 profiler (in-game sampling)",
            trace = name,
            created = DateTime.Now.ToString("yyyy-MM-dd HH:mm"),
            process = $"gmod (pid {state?.ProcessId ?? 0}){(state != null ? $" · {Tm.RendererName(state.Renderer)} · {state.Map}" : "")}",
            frameSource = "telemetry",
            mainTid = (int)(game.Count > 0 ? game[0].Tid : prof.GameTid),
            renderTid = render.Count > 0 ? (int)render[0].Tid : -1,
            sampleMs = Math.Round(gameInterval, 4),
            cpuCats = Cat.Cpu, waitCats = Cat.Wait,
            stats = new StatsOut
            {
                seconds = Math.Round(capture / 1000, 2), frames = nFrames,
                avgFps = Math.Round(nFrames / (capture / 1000), 1),
                low1 = Math.Round(1000 / worst1.Average(), 1), low01 = Math.Round(1000 / worst01.Average(), 1),
                p50 = Math.Round(median, 2), p95 = Math.Round(Pct(0.95), 2), p99 = Math.Round(Pct(0.99), 2), max = Math.Round(durs[^1], 2),
                spikeThreshold = Math.Round(spikeThreshold, 2), spikes = spikeIdx.Count,
                mainBusyPct = Math.Round(frames.Sum(f => f.c.Take(Cat.Unsampled).Sum()) / capture * 100, 1),
                luaPct = Math.Round(frames.Sum(f => f.lua) / capture * 100, 1),
            },
            totalsMs = totals.Select(x => Math.Round(x, 1)).ToArray(),
            baselineMs = baseline.Select(x => Math.Round(x, 3)).ToArray(),
            frames = frames, markers = markers, threads = threads.ToArray(),
            flame = flameAll.ToOut(0.0005),
            flameSpikes = flameSpike.Total > 0 ? flameSpike.ToOut(0.001) : null,
            diag = notes.ToArray(),
            stages = stages, notes = notes.ToArray(),
            gameHot = Analyzer.HotFunctions(gameCpu.Select(s => new Sample(0, (int)s.Tid, s.Stack)), sym, gameInterval, nFrames),
            renderHot = render.Count > 0 ? Analyzer.HotFunctions(renderCpu.Select(s => new Sample(0, (int)s.Tid, s.Stack)), sym, renderInterval, nFrames) : null,
        };
        if (bench != null) report.notes = report.notes.Prepend(Bench.Summary(bench)).ToArray();
        return report;
    }

    // Sections the template lacks: the per-thread hottest functions and the telemetry stages.
    const string ExtraSections = """
  <section class="panel">
    <h2>Hottest functions <span class="meta" id="hotMeta"></span></h2>
    <div class="grid2">
      <div><h2>Game thread</h2><div id="hotGame"></div></div>
      <div><h2>Render thread</h2><div id="hotRender"></div></div>
    </div>
    <div class="hint">Sampled inside the game about 1000 times a second per thread. Self: the function itself was running. Inclusive: it was on the stack. Milliseconds of CPU per frame; waits are left out (they show in each frame's detail).</div>
  </section>
  <section class="panel">
    <h2>Per-frame telemetry from the module <span class="meta">average per frame over the recording</span></h2>
    <table id="stages"></table>
    <pre id="profNotes"></pre>
  </section>

""";

    const string ExtraScript = """
<script>
(function () {
  const hotTable = (h, el) => {
    const box = document.getElementById(el);
    if (!h) { box.innerHTML = '<div class="empty">No samples for this thread.</div>'; return; }
    const rows = (title, list) => `<h2 style="margin-top:12px">${title}</h2>` + (list?.length
      ? `<table>${list.slice(0, 30).map(s => `<tr><td class="code">${esc(s.s)}</td><td class="n">${fmt(s.ms, 3)} ms</td></tr>`).join('')}</table>`
      : '<div class="empty">None.</div>');
    box.innerHTML = `<p>${fmt(h.cpuMsPerFrame, 2)} ms of CPU per frame</p>` + rows('Self', h.self) + rows('Inclusive', h.inclusive);
  };
  hotTable(DATA.gameHot, 'hotGame');
  hotTable(DATA.renderHot, 'hotRender');
  document.getElementById('hotMeta').textContent = `game thread ${DATA.mainTid}` + (DATA.renderTid > 0 ? ` · render thread ${DATA.renderTid}` : ' · render thread not known');
  const st = document.getElementById('stages');
  st.innerHTML = (DATA.stages || []).map(s => `<tr><td>${esc(s.s)}</td><td class="n">${fmt(s.ms, 3)}</td></tr>`).join('');
  document.getElementById('profNotes').textContent = (DATA.notes || []).join('\n');
})();
</script>

""";
}
