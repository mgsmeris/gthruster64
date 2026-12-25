using System.Globalization;

namespace GThruster64;

static class Program
{
    const string Usage = """
gthruster64 - external frame profiler for Garry's Mod (ETW, no game memory access)

  gthruster64 capture [max-seconds] [--name NAME] [--interval-ms 1] [--now]
      Optional deep tool (the launcher's F10 profile needs none of this):
      record with ETW kernel tracing (admin), then analyze. Start it any time: it waits for the game,
      then F11 in game starts and stops the recording. F9 marks a stutter.
      max-seconds is a safety stop (default 600). --now starts immediately.
      Shows a live overlay over the game; --no-overlay turns it off, F6 hides it.

  gthruster64 record [max-seconds] [--out FILE.etl] [--interval-ms 1] [--now]
      Same, without the analysis.

  gthruster64 live
      Overlay only (live frame times + where they go), no recording.

  gthruster64 analyze FILE.etl [--out report.html] [--process gmod]
      Build the per-frame report (also writes FILE.summary.json).

  gthruster64 bench [seconds] [--name NAME] [--wait] [--pid N]
      Benchmark from the in-game module's telemetry (no admin): records the
      running game's frames for the given time (default 60) and writes
      captures\NAME.bench.json and NAME.frames.csv. --wait starts it on F10 in
      game (F10 again stops it early).

  gthruster64 compare A.bench.json B.bench.json
      Side-by-side table of two benchmarks with deltas, % change and the
      better run per metric.

  gthruster64 report [SESSION] [OTHER]
      What a recorded session of play says: how smooth it ran, what limited the
      frames, where the time went, why the slow ones were slow, what would help
      most. SESSION is a file or part of its name in the sessions folder; without
      one the newest. Writes NAME.html and NAME.txt beside it. Two sessions are
      compared. The game records every session by itself (session_recording=1 in
      gthruster-options.txt), and the report is written when the game ends.

  gthruster64 companion --pid N [--no-overlay]
      What the launcher starts with every game start: the overlay from the
      module's telemetry, and the profiler: F10 in game starts and stops a
      recording that writes captures\NAME.bench.json, NAME.frames.csv and the
      full report NAME.html (frame times, telemetry stages, the game and render
      threads' hottest functions, sampled inside the game: no admin needed).
      Exits with the game, after writing the reports of its sessions; with
      --no-overlay it does only that. Adds the ETW CPU breakdown only when already elevated.

  gthruster64 stress [--map NAME] [--passes N] [--modes stock,addon] [--quick] [--profile]
      Scripted benchmark: loads the map in single player, flies over it and adds
      physics props, vehicles, NPCs, heavy Lua and explosions in fixed scenes, on
      the stock game and with gThruster64 (passes alternate, first is a warm-up).
      Writes a report with scores, FPS, 1% and 0.1% lows per scene. Default map
      rp_paralake_city_v6 (gm_construct when it is not installed). --no-warmup,
      --no-open, --keep-addon, --game "<GarrysMod folder>". --profile samples the
      game thread during the gThruster64 pass and lists the hottest functions per scene.

  gthruster64 launch [game arguments]
      Start Garry's Mod with the in-game module loaded before the game's own code
      (Steam must be running). Needed for lua_vm=1 in gthruster-options.txt.

Captures are written to .\captures\ by default.
""";

    static int Main(string[] args)
    {
        CultureInfo.DefaultThreadCurrentCulture = CultureInfo.InvariantCulture;
        CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
        if (args.Length == 0) { Console.WriteLine(Usage); return 1; }

        var opts = Opts.Parse(args.Skip(1).ToArray());
        try
        {
            switch (args[0].ToLowerInvariant())
            {
                case "record":
                {
                    var etl = opts.Get("out") ?? DefaultEtl(opts.Get("name"));
                    return Recorder.Record(etl, opts.Seconds(600), opts.Double("interval-ms", 1.0), opts.Get("now") != null, opts.Get("no-overlay") == null, opts.Get("no-inject") == null) ? 0 : 2;
                }
                case "capture":
                {
                    var etl = DefaultEtl(opts.Get("name"));
                    if (!Recorder.Record(etl, opts.Seconds(600), opts.Double("interval-ms", 1.0), opts.Get("now") != null, opts.Get("no-overlay") == null, opts.Get("no-inject") == null)) return 2;
                    var html = Path.ChangeExtension(etl, ".html");
                    Analyzer.Run(etl, html, opts.Get("process") ?? "gmod");
                    return 0;
                }
                case "analyze":
                {
                    if (opts.Positional.Count == 0) { Console.WriteLine(Usage); return 1; }
                    var etl = Path.GetFullPath(opts.Positional[0]);
                    var html = opts.Get("out") ?? Path.ChangeExtension(etl, ".html");
                    Analyzer.Run(etl, html, opts.Get("process") ?? "gmod");
                    return 0;
                }
                case "live":
                    return Recorder.LiveOnly() ? 0 : 2;
                case "bench":
                    return Bench.Run(opts.Seconds(60), opts.Get("name"), opts.Get("wait") != null, (int)opts.Double("pid", 0));
                case "compare":
                    if (opts.Positional.Count < 2) { Console.WriteLine(Usage); return 1; }
                    return Bench.Compare(opts.Positional[0], opts.Positional[1]);
                case "companion":
                    return Companion.Run((int)opts.Double("pid", 0), overlay: opts.Get("no-overlay") == null);
                case "report":
                    return SessionReport.Run(opts.Positional);
                case "selftest-session":    // [known.g64s of sessiontest.exe]
                    return SessionSelfTest.Run(opts.Positional.FirstOrDefault());
                case "fake-telemetry": // debug: synthetic telemetry and a stand-in game window for companion --pid
                    return FakeTelemetry.Run(opts.Seconds(0));
                case "selftest-telemetry":
                    return SelfTest.Run();
                case "overlay-preview": // debug: render the overlay with synthetic frames to a PNG (--telemetry, --result)
                    OverlayForm.RenderPreview(opts.Positional.Count > 0 ? opts.Positional[0] : "overlay-preview.png",
                        opts.Get("telemetry") != null, opts.Get("result") != null);
                    return 0;
                case "stress":
                    return Stress.Run(opts);
                case "launch": // start the game with the module loaded first (needed for lua_vm=1)
                    return Injector.Launch(args.Skip(1));
                case "inject":
                {
                    var g = Injector.FindGame();
                    if (g == null) { Console.WriteLine("Garry's Mod is not running."); return 2; }
                    return Injector.Inject(g) ? 0 : 2;
                }
                case "re": // reverse engineering: gthruster64 re engine!sub_1DF188 [--callers]
                    Re.Run(opts.Positional[0], opts.Get("callers") != null, opts.Get("dis") != null,
                        opts.Get("len") is string l ? Convert.ToUInt32(l, 16) : 0);
                    return 0;
                case "rexref": // debug: code referencing data: gthruster64 rexref datacache 6E6E0 [len]
                    Re.DataRefs(opts.Positional[0], Convert.ToUInt32(opts.Positional[1], 16),
                        opts.Positional.Count > 2 ? Convert.ToUInt32(opts.Positional[2], 16) : 8);
                    return 0;
                case "restr": // debug: functions referencing a string: gthruster64 restr lua_shared abort
                    Re.StrRefs(opts.Positional[0], opts.Positional[1]);
                    return 0;
                case "gcsites": // debug: write and print the GC call sites the module will time
                    GcSites.Write(AppContext.BaseDirectory);
                    Console.WriteLine(File.ReadAllText(Path.Combine(AppContext.BaseDirectory, GcSites.FileName)));
                    return 0;
                case "peinfo": // debug: name a few addresses in a DLL
                {
                    var s = PeSymbols.For(opts.Positional[0]);
                    Console.WriteLine($"loaded={s.Loaded} {s.Stats}");
                    foreach (var r in opts.Positional.Skip(1)) Console.WriteLine($"  0x{r} -> {s.Name(Convert.ToUInt32(r, 16))}");
                    return 0;
                }
                default:
                    Console.WriteLine(Usage);
                    return 1;
            }
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"error: {ex.Message}");
            Console.Error.WriteLine(ex.StackTrace);
            return 3;
        }
    }

    static string DefaultEtl(string name)
    {
        // next to the tool (gthruster64\captures), not the current directory: an admin
        // terminal starts in System32
        var dir = Bench.CapturesDir();
        var stamp = DateTime.Now.ToString("yyyyMMdd-HHmmss");
        return Path.Combine(dir, string.IsNullOrEmpty(name) ? $"{stamp}.etl" : $"{stamp}-{name}.etl");
    }
}

sealed class Opts
{
    public readonly List<string> Positional = new();
    readonly Dictionary<string, string> named = new(StringComparer.OrdinalIgnoreCase);
    // switches without a value: the next argument stays positional
    static readonly HashSet<string> Switches = new(StringComparer.OrdinalIgnoreCase)
        { "now", "no-overlay", "no-inject", "wait", "callers", "dis", "telemetry", "result", "quick", "no-warmup", "no-open", "keep-addon", "profile" };

    public static Opts Parse(string[] a)
    {
        var o = new Opts();
        for (int i = 0; i < a.Length; i++)
        {
            if (a[i].StartsWith("--"))
            {
                var key = a[i][2..];
                var val = !Switches.Contains(key) && i + 1 < a.Length && !a[i + 1].StartsWith("--") ? a[++i] : "true";
                o.named[key] = val;
            }
            else o.Positional.Add(a[i]);
        }
        return o;
    }

    public string Get(string k) => named.TryGetValue(k, out var v) ? v : null;
    public double Double(string k, double def) => named.TryGetValue(k, out var v) && double.TryParse(v, out var d) ? d : def;
    public int Seconds(int def) => Positional.Count > 0 && int.TryParse(Positional[0], out var s) ? s : def;
}
