using System.Diagnostics;
using System.Globalization;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace GThruster64;

/// <summary>One benchmark's result, as written to NAME.bench.json.</summary>
sealed class BenchResult
{
    public string Name { get; set; } = "";
    public string Started { get; set; } = "";
    public long Frames { get; set; }
    public double DurationS { get; set; }
    public double AvgFps { get; set; }
    public double MedianMs { get; set; }
    public double P90Ms { get; set; }
    public double P95Ms { get; set; }
    public double P99Ms { get; set; }
    [JsonPropertyName("p99_9_ms")] public double P999Ms { get; set; }
    public double MaxMs { get; set; }
    [JsonPropertyName("low_1pct_fps")] public double Low1Fps { get; set; }
    [JsonPropertyName("low_0_1pct_fps")] public double Low01Fps { get; set; }
    public double StddevMs { get; set; }
    [JsonPropertyName("stutters_over_2x_median")] public long Stutters2xMedian { get; set; }
    [JsonPropertyName("stutters_over_50ms")] public long StuttersOver50Ms { get; set; }
    public string Renderer { get; set; } = "";
    public string ModuleVersion { get; set; } = "";
    public string GameBuild { get; set; } = "";
    public string Map { get; set; } = "";
    public bool SafeMode { get; set; }
    /// <summary>Per-frame averages of every telemetry frame field.</summary>
    public Dictionary<string, double> Averages { get; set; } = new();
    public long ShadersCompiled { get; set; }
    public long ShadersFromCache { get; set; }
    public long PipelinesMade { get; set; }
    public long ShaderCompiledEvents { get; set; }
    public long ShaderPrefetchedEvents { get; set; }
    public long HitchEvents { get; set; }
    public long FramesLost { get; set; }
}

static class Bench
{
    /// <summary>Every per-frame field: CSV columns and the averages.</summary>
    public static readonly (string Name, Func<TmFrame, double> Get)[] Fields =
    {
        ("frame_ms", f => f.FrameMs), ("game_ms", f => f.GameMs), ("render_wait_ms", f => f.RenderWaitMs),
        ("draw_ms", f => f.DrawMs), ("record_ms", f => f.RecordMs), ("present_ms", f => f.PresentMs),
        ("gpu_wait_ms", f => f.GpuWaitMs), ("shader_ms", f => f.ShaderMs), ("pipeline_ms", f => f.PipelineMs),
        ("draws", f => f.Draws), ("skipped", f => f.Skipped), ("waiting_shaders", f => f.WaitingShaders),
        ("shaders_compiled", f => f.ShadersCompiled), ("shaders_from_cache", f => f.ShadersFromCache),
        ("pipelines_made", f => f.PipelinesMade), ("constant_kb", f => f.ConstantKB), ("gc_ms", f => f.GcMs), ("gpu_ms", f => f.GpuMs), ("render_busy_ms", f => f.RenderBusyMs),
        ("generated", f => f.Generated),
    };

    static readonly JsonSerializerOptions Json = new()
    {
        WriteIndented = true,
        PropertyNamingPolicy = JsonNamingPolicy.SnakeCaseLower,
        NumberHandling = JsonNumberHandling.AllowNamedFloatingPointLiterals,
    };

    /// <summary>Nearest-rank percentile of an ascending list: the value at ceil(p/100 * N) - 1.</summary>
    public static double Percentile(IReadOnlyList<double> asc, double p)
    {
        if (asc.Count == 0) return 0;
        // rounded first: 99.9 / 100 * 1000 is 999.0000000000001 in doubles
        int i = (int)Math.Ceiling(Math.Round(p / 100.0 * asc.Count, 9)) - 1;
        return asc[Math.Clamp(i, 0, asc.Count - 1)];
    }

    /// <summary>
    /// FPS of the slowest frames: 1000 / mean of the slowest max(1, N * fraction) frame times
    /// (fraction 0.01 for the 1% low, 0.001 for the 0.1% low).
    /// </summary>
    public static double LowFps(IReadOnlyList<double> asc, double fraction)
    {
        if (asc.Count == 0) return 0;
        int k = Math.Max(1, (int)(asc.Count * fraction));
        double sum = 0;
        for (int i = asc.Count - k; i < asc.Count; i++) sum += asc[i];
        return 1000.0 / (sum / k);
    }

    public static BenchResult Compute(IReadOnlyList<TmFrame> frames, TmState state = null)
    {
        var r = new BenchResult();
        if (state != null)
        {
            r.Renderer = Tm.RendererName(state.Renderer);
            r.ModuleVersion = state.ModuleVersion; r.GameBuild = state.GameBuild; r.Map = state.Map; r.SafeMode = state.SafeMode;
        }
        r.Frames = frames.Count;
        if (frames.Count == 0) return r;
        var asc = frames.Select(f => (double)f.FrameMs).OrderBy(x => x).ToList();
        double total = asc.Sum();
        r.DurationS = total / 1000.0;
        r.AvgFps = frames.Count / r.DurationS;
        r.MedianMs = Percentile(asc, 50);
        r.P90Ms = Percentile(asc, 90);
        r.P95Ms = Percentile(asc, 95);
        r.P99Ms = Percentile(asc, 99);
        r.P999Ms = Percentile(asc, 99.9);
        r.MaxMs = asc[^1];
        r.Low1Fps = LowFps(asc, 0.01);
        r.Low01Fps = LowFps(asc, 0.001);
        double mean = total / asc.Count;
        r.StddevMs = Math.Sqrt(asc.Sum(x => (x - mean) * (x - mean)) / asc.Count);
        r.Stutters2xMedian = asc.Count(x => x > 2 * r.MedianMs);
        r.StuttersOver50Ms = asc.Count(x => x > 50);
        foreach (var (name, get) in Fields) r.Averages[name] = frames.Average(get);
        r.ShadersCompiled = frames.Sum(f => (long)f.ShadersCompiled);
        r.ShadersFromCache = frames.Sum(f => (long)f.ShadersFromCache);
        r.PipelinesMade = frames.Sum(f => (long)f.PipelinesMade);
        return r;
    }

    public static string CapturesDir()
    {
        // installed (next to the launcher, in Garry's Mod\gthruster64): captures\ beside the tool;
        // elsewhere (a build folder): captures\ beside the parent folder, as before
        var baseDir = AppContext.BaseDirectory;
        var dir = File.Exists(Path.Combine(baseDir, "gthruster64-launcher.exe"))
            ? Path.Combine(baseDir, "captures")
            : Path.GetFullPath(Path.Combine(baseDir, "..", "captures"));
        Directory.CreateDirectory(dir);
        return dir;
    }

    public static string DefaultName() => "bench-" + DateTime.Now.ToString("yyyyMMdd-HHmmss");

    /// <summary>Writes NAME.bench.json and NAME.frames.csv into dir; returns the json path.</summary>
    public static string Save(BenchResult r, IReadOnlyList<TmFrame> frames, long qpcFrequency, string dir)
    {
        Directory.CreateDirectory(dir);
        var json = Path.Combine(dir, r.Name + ".bench.json");
        File.WriteAllText(json, JsonSerializer.Serialize(r, Json));
        var csv = new StringBuilder();
        csv.Append("index,t_ms");
        foreach (var (name, _) in Fields) csv.Append(',').Append(name);
        csv.Append('\n');
        long q0 = frames.Count > 0 ? frames[0].QpcEnd : 0;
        double toMs = qpcFrequency > 0 ? 1000.0 / qpcFrequency : 0;
        for (int i = 0; i < frames.Count; i++)
        {
            var f = frames[i];
            csv.Append(f.Seq).Append(',').Append(((f.QpcEnd - q0) * toMs).ToString("0.###", CultureInfo.InvariantCulture));
            foreach (var (_, get) in Fields) csv.Append(',').Append(get(f).ToString("0.###", CultureInfo.InvariantCulture));
            csv.Append('\n');
        }
        File.WriteAllText(Path.Combine(dir, r.Name + ".frames.csv"), csv.ToString());
        return json;
    }

    public static BenchResult Load(string path) => JsonSerializer.Deserialize<BenchResult>(File.ReadAllText(path), Json);

    /// <summary>
    /// The game's own frames and the generated ones, always apart: generated pictures are no frames of the game, and no speed-up.
    /// </summary>
    public static string ShownLine(double gameFps, double generatedPerSecond)
    {
        long game = (long)Math.Round(gameFps), generated = (long)Math.Round(generatedPerSecond);
        return $"Game: {game} fps. Shown: {game + generated} pictures per second, {generated} of them generated.";
    }

    /// <summary>Generated pictures per frame of the game; 0 for results from before there were any.</summary>
    public static double GeneratedShare(BenchResult r) => r.Averages.GetValueOrDefault("generated");

    public static string Summary(BenchResult r) => FramesSummary(r) + (GeneratedShare(r) > 0 ? "\n" + ShownLine(r.AvgFps, r.AvgFps * GeneratedShare(r)) : "");

    static string FramesSummary(BenchResult r) =>
        $"{r.Frames} frames in {r.DurationS:0.0} s: {r.AvgFps:0.0} fps avg, 1% low {r.Low1Fps:0.0}, 0.1% low {r.Low01Fps:0.0}, " +
        $"median {r.MedianMs:0.00} ms, p99 {r.P99Ms:0.00} ms, stutters {r.Stutters2xMedian} (>2x median) / {r.StuttersOver50Ms} (>50 ms)";

    // ---- compare

    /// <summary>
    /// Why two runs say nothing about each other; null: they can be compared. While pictures are generated the game's own frames are held
    /// to half the monitor's rate and the graphics card has more to do: the difference would be that, whatever else changed.
    /// </summary>
    public static string WhyNotComparable(double generatedShareA, double generatedShareB)
    {
        if (generatedShareA > 0 == generatedShareB > 0) return null;
        string with = generatedShareA > 0 ? "A" : "B", without = generatedShareA > 0 ? "B" : "A";
        return $"Not compared: {with} ran with generated frames, {without} without. Generation holds the game's own frames to half the monitor's rate and " +
            "takes time of the graphics card, so the figures would show that and not what else changed. Record both with the same setting.";
    }

    public sealed record Row(string Metric, double A, double B, int Better, string Winner);

    /// <summary>Metric, value, and direction: +1 higher is better, -1 lower is better, 0 neither.</summary>
    static IEnumerable<(string, Func<BenchResult, double>, int)> Metrics()
    {
        yield return ("frames", r => r.Frames, 0);
        yield return ("duration s", r => r.DurationS, 0);
        yield return ("average fps", r => r.AvgFps, +1);
        yield return ("1% low fps", r => r.Low1Fps, +1);
        yield return ("0.1% low fps", r => r.Low01Fps, +1);
        yield return ("median ms", r => r.MedianMs, -1);
        yield return ("p90 ms", r => r.P90Ms, -1);
        yield return ("p95 ms", r => r.P95Ms, -1);
        yield return ("p99 ms", r => r.P99Ms, -1);
        yield return ("p99.9 ms", r => r.P999Ms, -1);
        yield return ("max ms", r => r.MaxMs, -1);
        yield return ("stddev ms", r => r.StddevMs, -1);
        yield return ("stutters >2x median", r => r.Stutters2xMedian, -1);
        yield return ("stutters >50 ms", r => r.StuttersOver50Ms, -1);
        yield return ("shaders compiled", r => r.ShadersCompiled, -1);
        yield return ("shaders from cache", r => r.ShadersFromCache, 0);
        yield return ("pipelines made", r => r.PipelinesMade, -1);
        foreach (var (name, _) in Fields)
        {
            if (name == "frame_ms") continue;   // the same as average fps
            // times and waits: lower is better; counts describe the scene
            int dir = name.EndsWith("_ms") || name is "skipped" or "waiting_shaders" or "shaders_compiled" or "pipelines_made" ? -1 : 0;
            yield return ("avg " + name, r => r.Averages.GetValueOrDefault(name), dir);
        }
    }

    public static List<Row> CompareRows(BenchResult a, BenchResult b)
    {
        var rows = new List<Row>();
        foreach (var (name, get, dir) in Metrics())
        {
            double va = get(a), vb = get(b);
            string win = dir == 0 ? "" : va == vb ? "=" : (vb > va) == (dir > 0) ? "B" : "A";
            rows.Add(new Row(name, va, vb, dir, win));
        }
        return rows;
    }

    public static string CompareText(BenchResult a, BenchResult b, string nameA, string nameB)
    {
        var sb = new StringBuilder();
        sb.AppendLine($"A: {nameA}  ({a.Renderer} {a.ModuleVersion}, {a.GameBuild}, {a.Map})");
        sb.AppendLine($"B: {nameB}  ({b.Renderer} {b.ModuleVersion}, {b.GameBuild}, {b.Map})");
        sb.AppendLine();
        if (WhyNotComparable(GeneratedShare(a), GeneratedShare(b)) is string why) return sb.AppendLine(why).ToString();
        sb.AppendLine($"{"metric",-24}{"A",12}{"B",12}{"delta",12}{"change",10}  better");
        sb.AppendLine(new string('-', 78));
        foreach (var r in CompareRows(a, b))
        {
            double d = r.B - r.A;
            string pct = r.A != 0 ? $"{d / Math.Abs(r.A) * 100:+0.0;-0.0;0.0}%" : (d == 0 ? "0.0%" : "n/a");
            sb.AppendLine($"{r.Metric,-24}{Num(r.A),12}{Num(r.B),12}{(d >= 0 ? "+" : "") + Num(d),12}{pct,10}  {r.Winner}");
        }
        int aw = 0, bw = 0;
        foreach (var r in CompareRows(a, b)) { if (r.Winner == "A") aw++; else if (r.Winner == "B") bw++; }
        sb.AppendLine();
        sb.AppendLine($"better in A: {aw} metrics, in B: {bw} metrics");
        return sb.ToString();
    }

    static string Num(double v) => v == Math.Round(v) ? v.ToString("0", CultureInfo.InvariantCulture)
        : Math.Abs(v) >= 1000 ? v.ToString("0", CultureInfo.InvariantCulture)
        : Math.Abs(v) >= 100 ? v.ToString("0.0", CultureInfo.InvariantCulture) : v.ToString("0.00", CultureInfo.InvariantCulture);

    // ---- the bench command

    const int VK_F10 = 0x79;

    /// <summary>
    /// gthruster64 bench: records the running game's telemetry frames for the given time (or,
    /// with wait, from F10 in game to F10 again, at most the given time) and saves the result.
    /// </summary>
    public static int Run(int seconds, string name, bool wait, int pid)
    {
        bool stop = false;
        ConsoleCancelEventHandler onCancel = (_, e) => { e.Cancel = true; stop = true; };
        Console.CancelKeyPress += onCancel;
        try
        {
            if (pid <= 0)
            {
                var g = Injector.FindGame();
                if (g == null) Console.WriteLine("Waiting for Garry's Mod to start ... (Ctrl+C to quit)");
                while (!stop && (g = Injector.FindGame()) == null) Thread.Sleep(1000);
                if (stop) return 1;
                pid = g.Id;
            }
            TelemetryReader reader = null;
            string why = null, shown = null;
            while (!stop && (reader = TelemetryReader.Open(pid, out why)) == null)
            {
                if (!ProcessAlive(pid)) { Console.WriteLine("The game exited."); return 2; }
                if (why != shown) { Console.WriteLine($"Waiting for telemetry from pid {pid}: {why}"); shown = why; }
                Thread.Sleep(500);
            }
            if (stop) return 1;
            using (reader)
            {
                if (wait)
                {
                    Console.WriteLine("Telemetry found. F10 in game = start the benchmark (F10 again stops it).");
                    while (!stop && !KeyDown(VK_F10)) { if (!ProcessAlive(pid)) return 2; Thread.Sleep(10); }
                    while (KeyDown(VK_F10)) Thread.Sleep(10);
                    if (stop) return 1;
                }
                var rec = new BenchRecorder(reader, string.IsNullOrEmpty(name) ? DefaultName() : name);
                Console.Beep(880, 120);
                Console.WriteLine($"BENCHMARK {rec.Name}: {seconds} s{(wait ? " (F10 stops earlier)" : "")}, Ctrl+C stops");
                var sw = Stopwatch.StartNew();
                int lastShown = 0;
                while (!stop && sw.Elapsed.TotalSeconds < seconds && ProcessAlive(pid))
                {
                    rec.Poll();
                    if (wait && KeyDown(VK_F10)) break;
                    int s = (int)sw.Elapsed.TotalSeconds;
                    if (s >= lastShown + 10) { lastShown = s; Console.WriteLine($"  {s} s, {rec.Frames.Count} frames"); }
                    Thread.Sleep(10);
                }
                rec.Poll();
                Console.Beep(440, 120);
                var (result, path) = rec.Finish(CapturesDir());
                Console.WriteLine(Summary(result));
                Console.WriteLine($"Saved {path}");
                Console.WriteLine($"      {Path.ChangeExtension(Path.ChangeExtension(path, null), ".frames.csv")}");
                return result.Frames > 0 ? 0 : 2;
            }
        }
        finally { Console.CancelKeyPress -= onCancel; }
    }

    public static int Compare(string a, string b)
    {
        BenchResult first = Load(a), second = Load(b);
        Console.Write(CompareText(first, second, Path.GetFileName(a), Path.GetFileName(b)));
        return WhyNotComparable(GeneratedShare(first), GeneratedShare(second)) == null ? 0 : 2;
    }

    static bool KeyDown(int vk) => (GetAsyncKeyState(vk) & 0x8000) != 0;
    [System.Runtime.InteropServices.DllImport("user32.dll")] static extern short GetAsyncKeyState(int vKey);

    public static bool ProcessAlive(int pid)
    {
        try { using var p = Process.GetProcessById(pid); return !p.HasExited; }
        catch { return false; }
    }
}

/// <summary>Collects a benchmark's frames and events from a reader, from now on.</summary>
sealed class BenchRecorder
{
    public readonly string Name;
    public readonly List<TmFrame> Frames = new();
    public readonly List<TmEvent> Events = new();
    public long CompiledEvents, PrefetchedEvents, HitchEvents;
    readonly TelemetryReader reader;
    readonly TmState start;
    readonly long lostAtStart;
    readonly DateTime started = DateTime.Now;
    readonly List<TmEvent> ev = new();

    /// <summary>Reads on its own: starts from the reader's current position.</summary>
    public BenchRecorder(TelemetryReader reader, string name)
    {
        this.reader = reader; Name = name;
        reader.SkipToNow();
        start = reader.State();
        lostAtStart = reader.FramesLost;
    }

    /// <summary>Fed by someone else's reader (the overlay's monitor).</summary>
    public BenchRecorder(TmState state, string name, long lostAtStart)
    {
        Name = name; start = state; this.lostAtStart = lostAtStart;
    }

    public void Poll()
    {
        reader.ReadFrames(Frames);
        ev.Clear();
        reader.ReadEvents(ev);
        Add(ev);
    }

    public void Add(IEnumerable<TmEvent> events)
    {
        foreach (var e in events)
        {
            Events.Add(e);
            if (e.Kind == Tm.EventShaderCompiled) CompiledEvents++;
            else if (e.Kind == Tm.EventShaderPrefetched) PrefetchedEvents++;
            else if (e.Kind == Tm.EventHitch) HitchEvents++;
        }
    }

    public (BenchResult, string) Finish(string dir, long framesLostNow = -1)
    {
        var r = Bench.Compute(Frames, start);
        r.Name = Name;
        r.Started = started.ToString("yyyy-MM-ddTHH:mm:ss");
        r.ShaderCompiledEvents = CompiledEvents;
        r.ShaderPrefetchedEvents = PrefetchedEvents;
        r.HitchEvents = HitchEvents;
        r.FramesLost = (framesLostNow >= 0 ? framesLostNow : reader?.FramesLost ?? 0) - lostAtStart;
        if (reader != null) { var now = reader.State(); if (now.Map != r.Map && now.Map.Length > 0) r.Map = r.Map.Length > 0 ? $"{r.Map} -> {now.Map}" : now.Map; }
        return (r, Bench.Save(r, Frames, start.QpcFrequency, dir));
    }
}
