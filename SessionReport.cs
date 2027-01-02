using System.Text;

namespace GThruster64;

/// <summary>
/// What a session file says: how smooth it ran, what each frame waited for, where its time went, why the slow ones were slow and
/// what an improvement could bring. Every figure is of frames of play; loading, open menus and a window without focus are apart.
/// </summary>
sealed class SessionAnalysis
{
    public enum Limit { GameThread, RenderThread, Gpu, Limiter, Present, Unknown }
    public static readonly string[] LimitNames = { "game thread", "render thread", "graphics card", "frame limiter", "present / display", "not told apart" };

    public const string Unnamed = "not named by any scope";
    // the order and names of native/session/stages.h
    public static readonly (string Column, string Label)[] Stages =
    {
        ("unnamed", Unnamed), ("wait_render", "waiting for the render thread"), ("wait_limiter", "frame limiter"), ("network", "network packets"),
        ("server", "local server"), ("lua_hooks", "Lua hooks and timers"), ("lua_panels", "Lua panels (HUD, menus)"), ("input", "input"), ("entities", "entity simulation"),
        ("bones", "animation (bones)"), ("view_setup", "view setup"), ("world", "world"), ("props", "static props"), ("models", "models"), ("translucents", "translucents"),
        ("particles", "particles"), ("shadows", "shadows"), ("vgui_paint", "interface painting"), ("vgui_think", "interface layout"), ("sound", "sound"),
        ("materials", "materials"), ("frame_end", "frame begin, end, window messages"), ("files", "files"),
    };
    static readonly string[] RenderParts = { "draw", "commit", "pass", "textures", "record", "pipelines" };
    public static readonly string[] LuaKinds = { "hook", "handler", "net message", "timer", "panel", "entity", "other call", "C function", "function", "file", "garbage collector", "compiler" };
    static readonly string[] Realms = { "client", "server", "menu" };
    const int LuaFunctionKind = 8, LuaCFunctionKind = 7;

    // A wait shorter than this (of the frame, and in ms) holds nothing back.
    const double WaitShare = 0.05, WaitLeastMs = 0.2;
    // The render thread waits this much of its frame for the graphics card or the display: it is not what limits.
    const double RenderWaitShare = 0.10;
    // The graphics card is busy this much of the render frame: it limits; less, and the display does.
    const double GpuBusyShare = 0.75;
    // Our Present call blocks inside when it takes longer.
    const double SwapCallBlocksMs = 1.0;
    // Without the limiter's own scope a frame that is mostly unnamed time may be the limiter's.
    const double MostlyUnnamed = 0.5;

    /// <summary>One frame with the render work that belongs to it.</summary>
    public sealed class Frame
    {
        public int Row;
        public double EndS, Ms, GpuMs, RenderMs;    // GpuMs: with the generated picture; RenderMs: the render thread's own work, without its waits
        public SessionFile.FrameFlags Flags;
        public Limit Limit = Limit.Unknown;
        public int Present = -1;                    // row of the present that held it up
        public bool Play => (Flags & SessionFile.FrameFlags.NotPlay) == 0;
    }
    public sealed record Cause(string Name, int Count, double TotalMs, double WorstMs, double ExtraMs, List<Slow> Frames);
    public sealed record Slow(SessionFile.SlowFrame Data, Frame Frame, string Cause, double ExtraMs);
    /// <summary>GainMs: per usual frame; SlowGainMs: per frame of the slowest 1 %. Both are upper bounds: the part gone altogether.</summary>
    public sealed record Advice(string Name, double GainMs, double SlowGainMs, string Sure, string Why);
    public sealed record LuaTotal(SessionFile.LuaRow Row, double SelfMs, double WithMs, long Calls, double WorstMs, long Samples, double InterpretedMs, long Bytes);
    public sealed record Marker(double AtS, List<Frame> Before);

    public readonly SessionFile File;
    public readonly List<Frame> All = new(), Play = new(), Slowest = new();
    public readonly List<Slow> SlowFrames = new();
    public readonly List<Cause> Causes = new();
    public readonly List<Advice> Advices = new();
    public readonly List<LuaTotal> Lua = new();
    public readonly List<Marker> Markers = new();
    public readonly List<(string Name, double Ms)> GpuPasses = new();
    /// <summary>Functions the game thread was in while no scope was open, by their share of that time.</summary>
    public readonly List<(string Name, double Share)> UnnamedPlaces = new();
    public int UnnamedMoments, KnownMoments;
    /// <summary>Generated pictures per frame of play. They are in no other figure: fps and frame times are those of the game's own frames.</summary>
    public double GeneratedShare;
    /// <summary>The graphics card's time for one of them, without the swap chain's own copies.</summary>
    public double GenerationMs;
    public readonly double[] LimitShare = new double[LimitNames.Length];
    public double Seconds, PlaySeconds, LoadingSeconds, MenuSeconds, UnfocusedSeconds;
    public double Average, Median, P95, P99, P999, Worst, Low1, Low01;
    /// <summary>The recorder's cost to the game thread as a share of the play time: its scopes and frame records, and the time it was stopped for stacks (StopsMeasured; else the sampler's time on all threads' stacks).</summary>
    public double OverheadShare;
    /// <summary>The file times each stop of the game thread for a stack; older ones only have the sampler's own time on the stacks of all threads, the unwinding included.</summary>
    public bool StopsMeasured;
    public int GameStops;
    public double GameStoppedMs, GameLongestStopMs;
    /// <summary>What the exact Lua times cost on top, estimated; null: they were taken, but how long Lua ran is not known.</summary>
    public double? LuaOverheadShare = 0;
    /// <summary>The recorder timed the engine's calls into Lua in one of so many frames (native/luacost_rows.h). 1: in all, as recordings before 0.2.88.</summary>
    readonly int exactLuaOneFrameIn;
    /// <summary>What the numbers of the Lua rows are, when they are not all exact.</summary>
    public string LuaTimesNote => exactLuaOneFrameIn == 1 ? ""
        : $" Calls of hooks, panels, entities and timers were timed and counted in one frame of {exactLuaOneFrameIn}, chosen at random, and the counts are scaled to all frames; in the others their time is sampled.";
    readonly double scopeNs;

    public SessionAnalysis(SessionFile file)
    {
        File = file;
        exactLuaOneFrameIn = int.TryParse(file.Info.GetValueOrDefault("lua_exact_one_frame_in"), out var frames) && frames > 1 ? frames : 1;
        scopeNs = double.TryParse(file.Info.GetValueOrDefault("scope_ns"), out var ns) ? ns : 0;
        BuildFrames();
        if (Play.Count > 0)
        {
            BuildStatistics();
            BuildLua();
            BuildSlowFrames();
            BuildGpuPasses();
            BuildMoments();
            BuildAdvice();
            BuildOverhead();
        }
        BuildMarkers();
    }

    // ---- the sources

    /// <summary>Nothing of this source is in the file because something stood in its way: a zero of it is no figure.</summary>
    public bool Missing(string source) => File.Sources.TryGetValue(source, out var s) && s.State == SessionFile.SourceState.Refused && s.Came == 0;
    /// <summary>The source a column comes from.</summary>
    public static string SourceOf(string column, bool present) => present ? "presents" : column switch
    {
        "gc_step" or "gc_full" => "collector", "lua_bytes" => "lua_memory", "file_ops" or "file_time" => "files", "net_in" or "net_out" => "network",
        "entity_updates" => "entity_updates", _ => "stages",
    };
    /// <summary>What is not in the file, refused sources first; empty when all of it is.</summary>
    public List<string> MissingLines()
    {
        var lines = new List<string>();
        if (File.Sources.Count == 0) lines.Add("this file is from before its sources were written down: a zero may be a figure that is missing");
        foreach (var s in File.Sources.Values.Where(s => s.State == SessionFile.SourceState.Refused))
            lines.Add(s.Came == 0 ? $"NOT RECORDED  {s.Label}: {s.Reason}" : $"ONLY AT FIRST  {s.Label}: {s.Reason}");
        double noStages = Play.Count == 0 ? 0 : Play.Count(x => x.Flags.HasFlag(SessionFile.FrameFlags.NoStages)) / (double)Play.Count;
        if (noStages > 0.001 && !Missing("stages")) lines.Add($"IN PART  stages of the frame: missing in {noStages * 100:F1} % of the frames");
        long lost = 0;
        for (int i = 0; i < File.Seconds.Rows; i++) lost += File.Seconds["frames_lost", i];
        if (lost > 0) lines.Add($"IN PART  {lost} frames were lost: the recorder's thread was held up");
        foreach (var s in File.Sources.Values.Where(s => s.State == SessionFile.SourceState.Empty)) lines.Add($"nothing came  {s.Label}: {s.Reason}");
        return lines;
    }

    // ---- frames and what limited them

    void BuildFrames()
    {
        var f = File.Frames;
        var p = File.Presents;
        var gpuOf = new Dictionary<uint, double>();
        for (int i = 0; i < p.Rows; i++)
            if (p["gpu", i] is uint gpu and > 0) gpuOf[p["gpu_present", i]] = gpu / SessionFile.TimeUnitsPerMs;
        int at = 0, counted = 0;        // counted: the presents whose generated pictures are; moments are rounded, so one can end in two frames
        long generated = 0;             // in play, as the time for them
        double generationMs = 0;
        for (int i = 0; i < f.Rows; i++)
        {
            var frame = new Frame { Row = i, EndS = f["end", i] / SessionFile.MomentsPerSecond, Ms = f.Ms("frame", i), Flags = (SessionFile.FrameFlags)f["flags", i] };
            // the longest of the presents that ended while the frame ran; when none did, the one that ended next
            uint end = f["end", i];
            double start = end - frame.Ms * (SessionFile.MomentsPerSecond / 1000);
            while (at < p.Rows && p["end", at] <= start) at++;
            if (at < p.Rows) frame.Present = at;
            for (int k = at; k < p.Rows && p["end", k] <= end; k++)
            {
                if (p["wall", k] > p["wall", frame.Present]) frame.Present = k;
                if (k < counted) continue;
                counted = k + 1;
                if (!frame.Play) continue;
                generated += p["generated", k];
                generationMs += p.Ms("generation_gpu", k);
            }
            if (frame.Present >= 0)
            {
                frame.GpuMs = gpuOf.GetValueOrDefault(p["number", frame.Present]);
                // the generation's time comes two or three frames late, as every time of the graphics card: close enough for a frame's share
                if (frame.GpuMs > 0) frame.GpuMs += p.Ms("generation_gpu", frame.Present);
                frame.RenderMs = Math.Max(0, p.Ms("wall", frame.Present) - p.Ms("starved", frame.Present) - RenderWaits(frame.Present));
            }
            frame.Limit = LimitOf(frame);
            All.Add(frame);
            double s = frame.Ms / 1000;
            Seconds += s;
            if (frame.Play) { Play.Add(frame); PlaySeconds += s; LimitShare[(int)frame.Limit]++; }
            else if (frame.Flags.HasFlag(SessionFile.FrameFlags.Loading)) LoadingSeconds += s;
            else if (frame.Flags.HasFlag(SessionFile.FrameFlags.Unfocused)) UnfocusedSeconds += s;
            else MenuSeconds += s;
        }
        for (int i = 0; i < LimitShare.Length; i++) LimitShare[i] /= Math.Max(1, Play.Count);
        GeneratedShare = (double)generated / Math.Max(1, Play.Count);
        GenerationMs = generationMs / Math.Max(1, generated);
    }

    /// <summary>What generated frames did in this session; null: there were none.</summary>
    public string GeneratedLine()
    {
        if (GeneratedShare <= 0) return null;
        double fps = 1000 / Average;
        return Bench.ShownLine(fps, fps * GeneratedShare) + (GenerationMs > 0 ? FormattableString.Invariant($" Each took the graphics card {GenerationMs:F1} ms.") : "");
    }
    public const string GeneratedNote = "Generated pictures make motion look smoother. They do not make the game faster, and input is a little later. While they are made " +
        "the game's own frames are held to just under half the monitor's rate; that wait is in \"waiting for the render thread\".";

    /// <summary>What the render thread waited for the graphics card and the display.</summary>
    double RenderWaits(int present)
    {
        var p = File.Presents;
        double call = p.Ms("swap_call", present);
        return p.Ms("slot_wait", present) + p.Ms("gpu_wait", present) + p.Ms("swap_wait", present) + (call > SwapCallBlocksMs ? call : 0);
    }

    Limit LimitOf(Frame frame)
    {
        var f = File.Frames;
        if (frame.Flags.HasFlag(SessionFile.FrameFlags.NoStages) && !frame.Flags.HasFlag(SessionFile.FrameFlags.WaitsKnown) || frame.Ms <= 0) return Limit.Unknown;
        double small = Math.Max(WaitShare * frame.Ms, WaitLeastMs), limiter = f.Ms("wait_limiter", frame.Row), wait = f.Ms("wait_render", frame.Row);
        if (!frame.Flags.HasFlag(SessionFile.FrameFlags.LimiterSeen) && f.Ms("unnamed", frame.Row) > MostlyUnnamed * frame.Ms) return Limit.Unknown;
        bool presentsItself = frame.Flags.HasFlag(SessionFile.FrameFlags.PresentsItself);
        if (presentsItself && frame.Present >= 0) wait = RenderWaits(frame.Present);
        if (Math.Max(limiter, wait) < small) return Limit.GameThread;
        if (limiter >= wait) return Limit.Limiter;
        if (frame.Present < 0) return Limit.Unknown;
        double wall = File.Presents.Ms("wall", frame.Present);
        // Both threads wait: the game is held back to leave room for the generated pictures, and the render thread has nothing to draw.
        if (File.Presents["generated", frame.Present] > 0 && File.Presents.Ms("starved", frame.Present) >= small) return Limit.Limiter;
        // A game thread that stops for a render thread with nothing else to do (a read-back, a drain) is still what the frame takes its time from.
        if (!presentsItself && File.Presents.Ms("starved", frame.Present) > wait) return Limit.GameThread;
        if (!presentsItself && RenderWaits(frame.Present) < RenderWaitShare * wall) return Limit.RenderThread;
        if (frame.GpuMs <= 0) return Limit.Unknown;
        return frame.GpuMs >= GpuBusyShare * wall ? Limit.Gpu : Limit.Present;
    }

    // ---- statistics

    public static double Percentile(double[] sorted, double share) => sorted.Length == 0 ? 0 : sorted[Math.Clamp((int)Math.Ceiling(share * sorted.Length) - 1, 0, sorted.Length - 1)];
    /// <summary>FPS over the slowest share of the frames.</summary>
    static double Low(double[] sorted, double share)
    {
        int n = Math.Max(1, (int)(sorted.Length * share));
        return 1000 / sorted[^n..].Average();
    }

    void BuildStatistics()
    {
        var sorted = Play.Select(x => x.Ms).Order().ToArray();
        Average = sorted.Average();
        Median = Percentile(sorted, 0.5); P95 = Percentile(sorted, 0.95); P99 = Percentile(sorted, 0.99); P999 = Percentile(sorted, 0.999);
        Worst = sorted[^1];
        Low1 = Low(sorted, 0.01); Low01 = Low(sorted, 0.001);
        Slowest.AddRange(Play.OrderByDescending(x => x.Ms).Take(Math.Max(1, Play.Count / 100)));
    }

    public double MeanMs(string column, IReadOnlyCollection<Frame> of) => of.Count == 0 ? 0 : of.Average(x => File.Frames.Ms(column, x.Row));
    public double Mean(string column, IReadOnlyCollection<Frame> of) => of.Count == 0 ? 0 : of.Average(x => (double)File.Frames[column, x.Row]);
    public double PresentMean(string column, IReadOnlyCollection<Frame> of)
    {
        var with = of.Where(x => x.Present >= 0).ToList();
        return with.Count == 0 ? 0 : with.Average(x => (double)File.Presents[column, x.Present]);
    }

    // ---- Lua

    void BuildLua()
    {
        // seconds of loading would drown what play costs
        var play = new HashSet<int>(Play.Select(x => (int)x.EndS));
        var sums = new Dictionary<uint, LuaTotal>();
        foreach (var second in File.LuaSeconds.Where(s => play.Contains((int)(s.Time / SessionFile.MomentsPerSecond))))
            foreach (var (id, c) in second.Rows)
            {
                if (!File.LuaRows.TryGetValue(id, out var row)) continue;
                var t = sums.GetValueOrDefault(id) ?? new LuaTotal(row, 0, 0, 0, 0, 0, 0, 0);
                sums[id] = t with
                {
                    SelfMs = t.SelfMs + c.Exclusive / SessionFile.TimeUnitsPerMs, WithMs = t.WithMs + c.Inclusive / SessionFile.TimeUnitsPerMs, Calls = t.Calls + c.Calls,
                    WorstMs = Math.Max(t.WorstMs, c.Worst / SessionFile.TimeUnitsPerMs), Samples = t.Samples + c.Samples,
                    InterpretedMs = t.InterpretedMs + c.Interpreted / SessionFile.TimeUnitsPerMs, Bytes = t.Bytes + c.Bytes,
                };
            }
        Lua.AddRange(sums.Values.OrderByDescending(t => t.SelfMs));
    }

    public static string LuaName(SessionFile.LuaRow r)
    {
        string place = r.Source.Length == 0 ? "" : r.Line > 0 ? $"{r.Source}:{r.Line}" : r.Source;
        string name = r.Name.Length == 0 ? place : place.Length == 0 ? r.Name : $"{r.Name} ({place})";
        return $"{LuaKinds.ElementAtOrDefault(r.Kind) ?? "Lua"} {name}{(r.Realm == 0 ? "" : $" [{Realms.ElementAtOrDefault(r.Realm)}]")}";
    }

    // ---- slow frames

    void BuildSlowFrames()
    {
        var usual = Stages.Select(s => Percentile(Play.Select(x => File.Frames.Ms(s.Column, x.Row)).Order().ToArray(), 0.5)).ToArray();
        var byNumber = new Dictionary<uint, Frame>();
        foreach (var x in Play) byNumber[File.Frames["number", x.Row]] = x;
        foreach (var data in File.SlowFrames)
            if (byNumber.TryGetValue(data.Number, out var frame)) SlowFrames.Add(new Slow(data, frame, CauseOf(data, frame, usual), Math.Max(0, frame.Ms - Median)));
        Causes.AddRange(SlowFrames.GroupBy(s => s.Cause)
            .Select(g => new Cause(g.Key, g.Count(), g.Sum(s => s.Data.Ms), g.Max(s => s.Data.Ms), g.Sum(s => s.ExtraMs), g.OrderByDescending(s => s.Data.Ms).ToList()))
            .OrderByDescending(c => c.ExtraMs));
    }

    /// <summary>What takes the largest part of the time over a usual frame, named as closely as the records allow.</summary>
    string CauseOf(SessionFile.SlowFrame data, Frame frame, double[] usual)
    {
        const double Most = 0.5;        // a single thing is the cause when it is at least half of the extra time
        var f = File.Frames;
        int row = frame.Row;
        double extra = Math.Max(0.001, frame.Ms - Median);
        if (f.Ms("gc_step", row) + f.Ms("gc_full", row) > Most * extra) return "Lua garbage collection";
        if (f.Ms("file_time", row) > Most * extra) return "files read on the game thread";
        if (frame.Flags.HasFlag(SessionFile.FrameFlags.NoStages)) return "no stages recorded";
        int stage = Enumerable.Range(0, Stages.Length).MaxBy(i => f.Ms(Stages[i].Column, row) - usual[i]);
        switch (Stages[stage].Column)
        {
            case "wait_render": return RenderCause(frame, extra, Most);
            case "lua_hooks":
            case "lua_panels":
            {
                var top = data.Lua.Where(l => File.LuaRows.TryGetValue(l.Row, out var r) && r.Kind is LuaFunctionKind or LuaCFunctionKind)
                    .OrderByDescending(l => l.Cells.Exclusive).FirstOrDefault();
                if (top.Cells.Exclusive / SessionFile.TimeUnitsPerMs > Most * extra) return "Lua: " + LuaName(File.LuaRows[top.Row]);
                var entry = data.Lua.Where(l => File.LuaRows.TryGetValue(l.Row, out var r) && r.Kind is not (LuaFunctionKind or LuaCFunctionKind))
                    .OrderByDescending(l => l.Cells.Inclusive).FirstOrDefault();
                if (entry.Cells.Inclusive / SessionFile.TimeUnitsPerMs > Most * extra) return "Lua: " + LuaName(File.LuaRows[entry.Row]);
                return Stages[stage].Label;
            }
            case "unnamed":
            {
                var game = data.Threads.FirstOrDefault(t => t.Kind == 0);
                if (game == null || game.Stacks.Count == 0) return "time no scope names";
                return "time no scope names, in " + FrameName(game.Stacks.MaxBy(s => s.Samples).Stack);
            }
            default: return Stages[stage].Label;
        }
    }
    string RenderCause(Frame frame, double extra, double most)
    {
        if (frame.Present < 0) return "waiting for the render thread";
        var p = File.Presents;
        if (p.Ms("pipelines", frame.Present) > most * extra)
            return p["shaders_compiled", frame.Present] > 0 ? "shaders compiled while drawing" : "pipelines made while drawing";
        if (p.Ms("textures", frame.Present) > most * extra) return "texture work of the render thread";
        return frame.Limit switch
        {
            Limit.Gpu => "graphics card",
            Limit.Present => "waiting for the display",
            _ => "render thread: " + RenderParts.MaxBy(c => p.Ms(c, frame.Present)),
        };
    }

    // ---- addresses

    string gameRoot;
    /// <summary>The game's folder, where the file still lies in its gthruster64\sessions; else null, and addresses stay numbers.</summary>
    string GameRoot() => gameRoot ??= System.IO.Path.GetDirectoryName(System.IO.Path.GetDirectoryName(System.IO.Path.GetDirectoryName(System.IO.Path.GetFullPath(File.Path)))) ?? "";

    public string AddressName(ulong address)
    {
        for (int i = File.ModuleLists.Count - 1; i >= 0; i--)
            foreach (var m in File.ModuleLists[i])
            {
                if (address < m.Base || address - m.Base >= m.Size) continue;
                uint rva = (uint)(address - m.Base);
                string file = System.IO.Path.GetFileName(m.Path), path = m.Path.StartsWith("windows\\", StringComparison.OrdinalIgnoreCase)
                    ? System.IO.Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), m.Path[8..]) : System.IO.Path.Combine(GameRoot(), m.Path);
                // a DLL replaced since (an update of the game or of ours) would name the wrong functions
                return SameBuild(path, m.Timestamp) ? $"{file}!{PeSymbols.For(path).Name(rva)}" : $"{file}+{rva:X}";
            }
        return "code made at run time (Lua's compiler)";
    }
    static readonly Dictionary<string, uint> timestamps = new(StringComparer.OrdinalIgnoreCase);
    static bool SameBuild(string path, uint timestamp)
    {
        if (!timestamps.TryGetValue(path, out uint own))
        {
            try
            {
                using var r = new System.Reflection.PortableExecutable.PEReader(System.IO.File.OpenRead(path));
                own = (uint)r.PEHeaders.CoffHeader.TimeDateStamp;
            }
            catch (Exception e) when (e is IOException or UnauthorizedAccessException or BadImageFormatException) { own = 0; }
            timestamps[path] = own;
        }
        return own != 0 && own == timestamp;
    }
    /// <summary>The innermost frame of a stack that says something: a wait inside Windows is named by who waits.</summary>
    public string FrameName(uint stack)
    {
        if (!File.Stacks.TryGetValue(stack, out var addresses) || addresses.Length == 0) return "?";
        string first = AddressName(addresses[0]);
        bool system(string n) => n.StartsWith("ntdll.dll", StringComparison.OrdinalIgnoreCase) || n.StartsWith("kernel", StringComparison.OrdinalIgnoreCase);
        if (!system(first)) return first;
        var caller = addresses.Skip(1).Select(AddressName).FirstOrDefault(n => !system(n));
        return caller == null ? first : $"{caller} (inside {first.Split('!')[^1]})";
    }

    // ---- the graphics card's passes

    void BuildGpuPasses()
    {
        double frames = File.Gpu.Sum(g => (double)g.Frames);
        if (frames <= 0) return;
        GpuPasses.AddRange(File.Gpu.SelectMany(g => g.Passes.Select(p => (p.Name, Ms: p.Ms * g.Frames))).GroupBy(p => p.Name)
            .Select(g => (g.Key, g.Sum(p => p.Ms) / frames)).Where(p => p.Item2 > 0).OrderByDescending(p => p.Item2));
    }

    // ---- the time no scope names

    void BuildMoments()
    {
        var play = new HashSet<int>(Play.Select(x => (int)x.EndS));
        var known = File.Moments.Where(m => m.Stage != SessionFile.UnknownStage && play.Contains((int)(m.Time / SessionFile.MomentsPerSecond))).ToList();
        var unnamed = known.Where(m => m.Stage == 0).ToList();
        KnownMoments = known.Count;
        UnnamedMoments = unnamed.Count;
        UnnamedPlaces.AddRange(unnamed.GroupBy(m => FrameName(m.Stack)).Select(g => (g.Key, g.Count() / (double)unnamed.Count)).OrderByDescending(p => p.Item2));
    }
    /// <summary>The part of the game thread's frame no scope names.</summary>
    public double UnnamedShare(IReadOnlyCollection<Frame> of) => MeanMs("unnamed", of) / Math.Max(1e-9, of.Average(x => x.Ms));

    // ---- what would help most

    /// <summary>
    /// The frame is as long as the longest of game thread, render thread and graphics card. Taking a part out of one of them helps only
    /// until the next one is the longest; under the frame limiter it does not help at all.
    /// </summary>
    double Gain(IReadOnlyCollection<Frame> of, int side, Func<Frame, double> part)
    {
        double sum = 0;
        foreach (var x in of)
        {
            if (x.Limit is Limit.Limiter or Limit.Present or Limit.Unknown) continue;
            double[] times = { GameMs(x), x.RenderMs, x.GpuMs };
            double before = times.Max();
            times[side] = Math.Max(0, times[side] - part(x));
            sum += Math.Min(before - times.Max(), x.Ms);
        }
        return of.Count == 0 ? 0 : sum / of.Count;
    }
    /// <summary>The game thread's own work in a frame, without its waits.</summary>
    public double GameMs(Frame x) => Math.Max(0, x.Ms - File.Frames.Ms("wait_render", x.Row) - File.Frames.Ms("wait_limiter", x.Row));

    void BuildAdvice()
    {
        const double LeastMs = 0.01;
        var f = File.Frames;
        var p = File.Presents;
        void Add(string name, int side, Func<Frame, double> part, string sure, string why)
        {
            double gain = Gain(Play, side, part), slow = Gain(Slowest, side, part);
            if (gain >= LeastMs || slow >= LeastMs) Advices.Add(new Advice(name, gain, slow, sure, why));
        }
        const string Measured = "high", Shared = "medium", Sampled = "low";
        foreach (var (column, label) in Stages)
            if (column is not ("wait_render" or "wait_limiter"))
                Add(label, 0, x => f.Ms(column, x.Row), Measured, column == "unnamed" ? "measured; what it is, the stacks taken in it say" : "measured on the game thread in every frame");
        Add("Lua garbage collection", 0, x => f.Ms("gc_step", x.Row) + f.Ms("gc_full", x.Row), Measured, "measured; it is part of the stages it ran in");
        Add("files read on the game thread", 0, x => f.Ms("file_time", x.Row), Measured, "measured; it is part of the stages it ran in");
        foreach (var part in RenderParts)
            Add("render thread: " + part, 1, x => x.Present < 0 ? 0 : p.Ms(part, x.Present), Shared, "measured per present; parts can lie inside each other");
        double gpu = Math.Max(0.001, GpuPasses.Sum(g => g.Ms));
        foreach (var (name, ms) in GpuPasses)
            Add("graphics card: " + name, 2, x => x.GpuMs * ms / gpu, Shared, "the pass's average share of the graphics card's time");
        foreach (var t in Lua.Where(t => t.Row.Kind is LuaFunctionKind or LuaCFunctionKind).Take(10))
        {
            double each = t.SelfMs / Math.Max(1, Play.Count);
            Add("Lua: " + LuaName(t.Row), 0, x => each, t.Row.Counted ? Shared : Sampled, "average over the session; a server's script, so ours to run faster, not to change");
        }
        Advices.Sort((a, b) => b.GainMs + b.SlowGainMs / 10 != a.GainMs + a.SlowGainMs / 10
            ? (b.GainMs + b.SlowGainMs / 10).CompareTo(a.GainMs + a.SlowGainMs / 10) : string.CompareOrdinal(a.Name, b.Name));
    }

    // ---- the recorder itself

    void BuildOverhead()
    {
        double game = Play.Sum(x => File.Frames.Ms("own", x.Row) + File.Frames["scopes", x.Row] * scopeNs / 1e6);
        StopsMeasured = File.Seconds.Has("game_stopped");
        double stopped = 0;
        for (int i = 0; i < File.Seconds.Rows; i++)
        {
            stopped += File.Seconds.Ms(StopsMeasured ? "game_stopped" : "suspended", i);
            GameStops += (int)File.Seconds["game_stops", i];
            GameLongestStopMs = Math.Max(GameLongestStopMs, File.Seconds.Ms("game_longest_stop", i));
        }
        if (StopsMeasured) GameStoppedMs = stopped;
        OverheadShare = (game + stopped) / Math.Max(1e-9, Play.Sum(x => x.Ms));
        if (File.LuaRows.Count == 0) return;
        // native/session/costtest.cpp: up to 2.5 % of the time Lua runs, from run to run; more for scripts that make very many tables.
        // Measured with a script that called no C function, so what the recorder adds to every call from Lua into C is not in it.
        // With exact times in a share of the frames, and that script calling 2,000 C functions a frame: 1.2 % on average.
        const double OfLuaTime = 0.025, OfLuaTimeInShare = 0.012;
        LuaOverheadShare = Missing("stages") ? null : (exactLuaOneFrameIn == 1 ? OfLuaTime : OfLuaTimeInShare) * (MeanMs("lua_hooks", Play) + MeanMs("lua_panels", Play)) / Math.Max(1e-9, Average);
    }
    public string OverheadLine()
    {
        string measured = FormattableString.Invariant($"{OverheadShare * 100:F2} %");
        string parts = StopsMeasured ? "scopes, records and the game thread's stops for stacks, measured"
            : "scopes and records, measured, and the sampler's whole time on the stacks of all threads, which is more than the game thread was stopped for";
        return LuaOverheadShare switch
        {
            null => $"at least {measured} of the frame time ({parts}; what the exact Lua times cost is not in it and not known)",
            0 => $"{measured} of the frame time ({parts}; no exact Lua times were taken)",
            double lua when exactLuaOneFrameIn > 1 => FormattableString.Invariant($"about {(OverheadShare + lua) * 100:F1} % of the frame time ({measured} for {parts}; about {lua * 100:F1} % estimated for the Lua times, exact in one frame of {exactLuaOneFrameIn})"),
            double lua => FormattableString.Invariant($"about {(OverheadShare + lua) * 100:F1} % of the frame time ({measured} for {parts}; about {lua * 100:F1} % estimated for the exact Lua times, without what they add to calls from Lua into C functions)"),
        };
    }
    /// <summary>
    /// The recorder ends a file that has become long or large and goes on in a new one (native/session/format.h, the Info block): which
    /// part of such a stay this file is. Null for a stay in one file.
    /// </summary>
    public string PartLine()
    {
        bool follows = File.Info.TryGetValue("part", out var part);
        bool followed = File.Info.ContainsKey("next_part");
        if (!follows && !followed) return null;
        return $"Part {(follows ? part : "1")} of a stay too long or too large for one file: " +
            (!follows ? "it goes on in the next session" : followed ? "it follows the session before it and goes on in the next one" : "it follows the session before it");
    }

    // ---- the marker key

    void BuildMarkers()
    {
        const double SecondsBefore = 5;
        foreach (var e in File.Events.Where(e => e.Kind == SessionFile.EventKind.Marker))
        {
            double at = e.Time / SessionFile.MomentsPerSecond;
            Markers.Add(new Marker(at, All.Where(x => x.EndS > at - SecondsBefore && x.EndS <= at).ToList()));
        }
    }
}

/// <summary>gthruster64 report: the text and HTML of one session, and the comparison of two.</summary>
static class SessionReport
{
    public static string FolderOf()
    {
        var own = AppContext.BaseDirectory;
        return File.Exists(Path.Combine(own, "gthruster64-launcher.exe")) ? Path.Combine(own, "sessions") : Path.GetFullPath(Path.Combine(own, "..", "sessions"));
    }

    /// <summary>A path, or part of a session's file name; null: the newest.</summary>
    static string Find(string wanted)
    {
        if (wanted != null && File.Exists(wanted)) return Path.GetFullPath(wanted);
        var folder = FolderOf();
        var all = Directory.Exists(folder) ? Directory.GetFiles(folder, "*" + SessionFile.Extension) : Array.Empty<string>();
        return all.Where(f => wanted == null || Path.GetFileName(f).Contains(wanted, StringComparison.OrdinalIgnoreCase)).OrderByDescending(Path.GetFileName).FirstOrDefault()
            ?? throw new FileNotFoundException(wanted == null ? $"no sessions in {folder}" : $"no session named {wanted} in {folder}");
    }

    public static int Run(List<string> sessions)
    {
        if (sessions.Count >= 2)
        {
            var a = new SessionAnalysis(SessionFile.Read(Find(sessions[0])));
            var b = new SessionAnalysis(SessionFile.Read(Find(sessions[1])));
            Console.Write(CompareText(a, b));
            var path = Path.Combine(Path.GetDirectoryName(b.File.Path)!, $"{Path.GetFileNameWithoutExtension(a.File.Path)}-against-{Path.GetFileNameWithoutExtension(b.File.Path)}.html");
            File.WriteAllText(path, SessionHtml.Compare(a, b));
            Console.WriteLine($"\nReport {path}");
            return WhyNotComparable(a, b) == null ? 0 : 2;
        }
        var (text, html) = Write(Find(sessions.FirstOrDefault()));
        Console.Write(text);
        Console.WriteLine($"\nReport {html}");
        return 0;
    }

    /// <summary>NAME.html and NAME.txt beside the session.</summary>
    public static (string Text, string Html) Write(string session)
    {
        var a = new SessionAnalysis(SessionFile.Read(session));
        var text = Text(a);
        var html = Path.ChangeExtension(session, ".html");
        File.WriteAllText(Path.ChangeExtension(session, ".txt"), text);
        File.WriteAllText(html, SessionHtml.Page(a));
        return (text, html);
    }

    /// <summary>After a game has ended: the reports of the sessions it wrote.</summary>
    public static void WriteNew(DateTime sinceUtc)
    {
        var folder = FolderOf();
        if (!Directory.Exists(folder)) return;
        foreach (var file in Directory.GetFiles(folder, "*" + SessionFile.Extension).Where(f => File.GetLastWriteTimeUtc(f) >= sinceUtc))
            try { Write(file); }
            catch (Exception e) when (e is IOException or InvalidDataException or UnauthorizedAccessException or ArgumentOutOfRangeException)
            {
                File.WriteAllText(Path.ChangeExtension(file, ".txt"), $"This session could not be read: {e.Message}\n");
            }
    }

    static string Cut(string s, int n) => s.Length <= n ? s : "..." + s[^(n - 3)..];

    /// <summary>At most 80 lines.</summary>
    public static string Text(SessionAnalysis a)
    {
        const int MostLines = 80;
        var t = new StringBuilder();
        var info = a.File.Info;
        t.AppendLine($"Session {Path.GetFileNameWithoutExtension(a.File.Path)}  map {info.GetValueOrDefault("map", "?")}  gThruster64 {info.GetValueOrDefault("version", "?")}{(a.File.Ended ? "" : "  (cut off: the game ended without closing it)")}");
        t.AppendLine($"{a.Seconds / 60:F1} min: play {a.PlaySeconds / 60:F1}, loading {a.LoadingSeconds / 60:F1}, menu open {a.MenuSeconds / 60:F1}, window not in focus {a.UnfocusedSeconds / 60:F1}");
        if (a.PartLine() is string part) t.AppendLine(part);
        foreach (var line in a.MissingLines()) t.AppendLine("  " + line);
        if (a.Play.Count == 0) return t.AppendLine("No frames of play were recorded.").ToString();
        t.AppendLine($"{a.Play.Count} frames of play, {1000 / a.Average:F0} fps on average; 1 % low {a.Low1:F0}, 0.1 % low {a.Low01:F0}");
        if (a.GeneratedLine() is string generated) t.AppendLine(generated).AppendLine(SessionAnalysis.GeneratedNote);
        t.AppendLine($"frame ms: average {a.Average:F2}  median {a.Median:F2}  p95 {a.P95:F2}  p99 {a.P99:F2}  p99.9 {a.P999:F2}  worst {a.Worst:F1}");
        t.AppendLine($"recording cost {a.OverheadLine()}");
        if (a.StopsMeasured) t.AppendLine(FormattableString.Invariant($"for its stacks the game thread was stopped {a.GameStops} times, {a.GameStoppedMs:F1} ms in all, {a.GameLongestStopMs * 1000:F0} us at the longest"));
        t.AppendLine().AppendLine("What limited the frames");
        t.AppendLine("  " + string.Join("   ", Enumerable.Range(0, a.LimitShare.Length).Where(i => a.LimitShare[i] > 0).OrderByDescending(i => a.LimitShare[i])
            .Select(i => $"{SessionAnalysis.LimitNames[i]} {a.LimitShare[i] * 100:F1} %")));
        t.AppendLine().AppendLine($"{"Game thread, ms per frame",-34}{"usual",8}{"slowest 1 %",13}");
        foreach (var (column, label) in SessionAnalysis.Stages.Where(s => a.MeanMs(s.Column, a.Slowest) >= 0.005 || a.MeanMs(s.Column, a.Play) >= 0.005).OrderByDescending(s => a.MeanMs(s.Column, a.Play)).Take(14))
            t.AppendLine($"  {label,-32}{a.MeanMs(column, a.Play),8:F2}{a.MeanMs(column, a.Slowest),13:F2}");
        t.AppendLine($"  {a.UnnamedShare(a.Play) * 100:F1} % of the frame is in no scope ({a.UnnamedShare(a.Slowest) * 100:F1} % of the slowest)" +
            (a.UnnamedPlaces.Count == 0 ? "" : $"; the game thread was then in, by {a.UnnamedMoments} stacks:"));
        foreach (var (name, share) in a.UnnamedPlaces.Take(4)) t.AppendLine($"    {Cut(name, 60),-60}{share * 100,6:F0} %");
        t.AppendLine().AppendLine("What would help most (ms per frame at most, if the part were gone)");
        foreach (var x in a.Advices.Take(12)) t.AppendLine($"  {Cut(x.Name, 60),-60}{x.GainMs,7:F2}  slowest 1 %{x.SlowGainMs,7:F2}  sure: {x.Sure}");
        t.AppendLine().AppendLine($"Slow frames: {a.SlowFrames.Count}");
        foreach (var c in a.Causes.Take(12)) t.AppendLine($"  {Cut(c.Name, 60),-60}{c.Count,5} x  {c.ExtraMs,8:F0} ms extra  worst {c.WorstMs:F0} ms");
        if (a.Lua.Count > 0)
        {
            t.AppendLine().AppendLine("Lua, own time in ms per frame");
            foreach (var l in a.Lua.Where(l => l.Row.Kind is 7 or 8).Take(8))
                t.AppendLine($"  {Cut(SessionAnalysis.LuaName(l.Row), 60),-60}{l.SelfMs / a.Play.Count,8:F3}{(l.Row.Counted ? $"  {(a.LuaTimesNote.Length > 0 ? "about " : "")}{l.Calls} calls" : "  sampled")}");
        }
        if (a.Markers.Count > 0) t.AppendLine().AppendLine($"Markers (F9): {a.Markers.Count}; the worst frame of the 5 s before each: " +
            string.Join(", ", a.Markers.Take(10).Select(m => m.Before.Count == 0 ? "-" : $"{m.Before.Max(x => x.Ms):F0} ms")));
        var lines = t.ToString().Split('\n');
        return lines.Length <= MostLines ? t.ToString() : string.Join('\n', lines.Take(MostLines - 1)) + "\n";
    }

    /// <summary>The rows of a comparison: name, the two values, and whether less is better.</summary>
    public static List<(string Name, double A, double B, bool LessIsBetter)> CompareRows(SessionAnalysis a, SessionAnalysis b)
    {
        var rows = new List<(string, double, double, bool)>
        {
            ("average fps", 1000 / Math.Max(0.001, a.Average), 1000 / Math.Max(0.001, b.Average), false), ("1 % low, fps", a.Low1, b.Low1, false), ("0.1 % low, fps", a.Low01, b.Low01, false),
            ("average, ms", a.Average, b.Average, true), ("median, ms", a.Median, b.Median, true), ("p95, ms", a.P95, b.P95, true), ("p99, ms", a.P99, b.P99, true),
            ("p99.9, ms", a.P999, b.P999, true), ("worst, ms", a.Worst, b.Worst, true),
            ("slow frames per minute", a.SlowFrames.Count / Math.Max(1e-3, a.PlaySeconds / 60), b.SlowFrames.Count / Math.Max(1e-3, b.PlaySeconds / 60), true),
        };
        foreach (var (column, label) in SessionAnalysis.Stages) rows.Add((label + ", ms", a.MeanMs(column, a.Play), b.MeanMs(column, b.Play), true));
        if (!a.Missing("gpu_time") && !b.Missing("gpu_time")) rows.Add(("graphics card, ms", a.Play.Count == 0 ? 0 : a.Play.Average(x => x.GpuMs), b.Play.Count == 0 ? 0 : b.Play.Average(x => x.GpuMs), true));
        if (!a.Missing("presents") && !b.Missing("presents")) rows.Add(("render thread's work, ms", a.Play.Count == 0 ? 0 : a.Play.Average(x => x.RenderMs), b.Play.Count == 0 ? 0 : b.Play.Average(x => x.RenderMs), true));
        return rows;
    }

    /// <summary>Why the two may not be comparable, and which options differ.</summary>
    public static List<string> CompareNotes(SessionAnalysis a, SessionAnalysis b)
    {
        var notes = new List<string>();
        string Of(SessionAnalysis x, string key) => x.File.Info.GetValueOrDefault(key, "");
        if (Of(a, "map") != Of(b, "map")) notes.Add($"different maps: {Of(a, "map")} and {Of(b, "map")}");
        else if (Of(a, "server") != Of(b, "server")) notes.Add("different servers");
        double Players(SessionAnalysis x) => x.File.Seconds.Rows == 0 ? 0 : Enumerable.Range(0, x.File.Seconds.Rows).Average(i => (double)x.File.Seconds["players", i]);
        foreach (var (x, which) in new[] { (a, "A"), (b, "B") })
            foreach (var s in x.File.Sources.Values.Where(s => s.State == SessionFile.SourceState.Refused)) notes.Add($"{which} has no {s.Label}: {s.Reason}");
        notes.Add($"players in range on average: {Players(a):F0} and {Players(b):F0}");
        foreach (var key in a.File.Info.Keys.Union(b.File.Info.Keys).Where(k => k == "version" || k.StartsWith("option.")).Order())
            if (Of(a, key) != Of(b, key)) notes.Add($"{key}: {Of(a, key)} -> {Of(b, key)}");
        return notes;
    }

    /// <summary>As for two benchmarks (Bench.WhyNotComparable); null: they can be compared.</summary>
    public static string WhyNotComparable(SessionAnalysis a, SessionAnalysis b) => Bench.WhyNotComparable(a.GeneratedShare, b.GeneratedShare);

    public static string CompareText(SessionAnalysis a, SessionAnalysis b)
    {
        var t = new StringBuilder();
        t.AppendLine($"A  {Path.GetFileNameWithoutExtension(a.File.Path)}").AppendLine($"B  {Path.GetFileNameWithoutExtension(b.File.Path)}");
        foreach (var n in CompareNotes(a, b)) t.AppendLine("   " + n);
        if (WhyNotComparable(a, b) is string why) return t.AppendLine(why).ToString();
        t.AppendLine($"{"",-36}{"A",9}{"B",9}{"B - A",9}");
        foreach (var (name, x, y, less) in CompareRows(a, b).Where(r => r.A >= 0.005 || r.B >= 0.005))
            t.AppendLine($"  {name,-34}{x,9:F2}{y,9:F2}{y - x,9:+0.00;-0.00;0.00}{Verdict(x, y, less)}");
        return t.ToString();
    }
    /// <summary>Differences under 3 % are within what two visits to one server differ by anyway.</summary>
    public static string Verdict(double a, double b, bool lessIsBetter)
    {
        const double Noise = 0.03, LeastMs = 0.02;
        if (Math.Abs(b - a) <= Math.Max(Noise * Math.Max(a, b), LeastMs)) return "";
        return b < a == lessIsBetter ? "  better" : "  worse";
    }
}
