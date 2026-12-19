using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;
using System.Threading;

namespace GThruster64;

/// <summary>
/// "gthruster64 stress": a scripted, repeatable Garry's Mod benchmark run on the stock game and
/// on the game with gThruster64, then one report comparing both.
///
/// The scenario (stress/gt64_stress.lua, embedded) is installed as garrysmod/addons/gt64_stress
/// for the run and removed afterwards; it only acts when data/gt64stress/run.json exists. Each
/// pass starts the game through the launcher (GT64_LAUNCH=on or off, so both modes take the same
/// path), loads the map in single player, flies the camera over it while props, vehicles, NPCs,
/// Lua load and explosions are added, records every frame and writes its result; the runner then closes the game.
/// Passes alternate between the modes; the first pass of each mode is a warm-up (disk and shader
/// caches) and is shown but not scored.
/// </summary>
static class Stress
{
    public const string DefaultMap = "rp_paralake_city_v6";
    public const string FallbackMap = "gm_construct";

    public sealed class Frame { public double T, Ms, LuaMs; public int Phase; }
    public sealed class PhaseInfo { public string Name, Label; public double Start, Len; }
    public sealed class SceneProfile
    {
        public string Scene; public int Frames; public double CpuMsPerFrame, WaitMsPerFrame, ServerMsPerFrame;
        public List<(string Fn, List<(string Path, double Ms)> Paths)> Callers = new();
        public List<(string Fn, List<(string Addr, double Ms)> Addrs)> HotAddrs = new();
        public List<(string Fn, double Ms)> Self = new(), Inclusive = new();
    }
    public sealed class Workload { public string Name; public bool Server; public long Calls; public double Ms; }
    public sealed class PassData
    {
        public string Id, Mode, Map, GmodVersion, Branch, Jit;
        public int Width, Height, FocusLostFrames, Entities, Pass;
        public bool Warmup;
        public List<PhaseInfo> Phases = new();
        public List<Frame> Frames = new();
        public Dictionary<string, double> ServerTickMs = new();
        public List<Workload> Workloads = new();
        public List<SceneProfile> Profile = new();    // --profile: the game thread per scene
        public string Problem;    // why the pass is not valid, or null
    }

    public sealed class Stats
    {
        public int Frames;
        public double AvgFps, Low1, Low01, P50Ms, P99Ms, MaxMs, LuaMs, Stutters;   // stutters: frames over 50 ms per minute
        public double Seconds;
    }

    // ---------------------------------------------------------------- statistics

    public static Stats Compute(IEnumerable<Frame> frames)
    {
        var ms = frames.Select(f => f.Ms).Where(m => m > 0).ToList();
        var lua = frames.Select(f => f.LuaMs).ToList();
        var s = new Stats { Frames = ms.Count };
        if (ms.Count == 0) return s;
        double total = ms.Sum();
        var asc = ms.OrderBy(x => x).ToList();
        s.Seconds = total / 1000;
        s.AvgFps = ms.Count / (total / 1000);
        s.Low1 = Bench.LowFps(asc, 0.01);
        s.Low01 = Bench.LowFps(asc, 0.001);
        s.P50Ms = Bench.Percentile(asc, 50);
        s.P99Ms = Bench.Percentile(asc, 99);
        s.MaxMs = asc[^1];
        s.LuaMs = lua.Count > 0 ? lua.Average() : 0;
        s.Stutters = ms.Count(m => m > 50) / Math.Max(s.Seconds / 60, 1e-9);
        return s;
    }

    /// <summary>Score: 10 x (0.7 x geometric mean of the phases' average FPS + 0.3 x that of their 1% lows).</summary>
    public static double Score(IReadOnlyList<Stats> phases)
    {
        var ok = phases.Where(p => p.Frames > 0 && p.AvgFps > 0 && p.Low1 > 0).ToList();
        if (ok.Count == 0) return 0;
        double g(Func<Stats, double> f) => Math.Exp(ok.Average(p => Math.Log(f(p))));
        return Math.Round(10 * (0.7 * g(p => p.AvgFps) + 0.3 * g(p => p.Low1)));
    }

    public static double Median(IEnumerable<double> v)
    {
        var a = v.OrderBy(x => x).ToList();
        if (a.Count == 0) return 0;
        return a.Count % 2 == 1 ? a[a.Count / 2] : (a[a.Count / 2 - 1] + a[a.Count / 2]) / 2;
    }

    public static PassData Parse(string resultJson, string serverJson)
    {
        using var doc = JsonDocument.Parse(resultJson);
        var r = doc.RootElement;
        string S(string k) => r.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() : "";
        int I(string k) => r.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Number ? (int)v.GetDouble() : 0;
        var p = new PassData
        {
            Id = S("id"), Mode = S("mode"), Map = S("map"), GmodVersion = S("gmodVersion"), Branch = S("branch"), Jit = S("jit"),
            Width = I("width"), Height = I("height"), FocusLostFrames = I("focusLostFrames"), Entities = I("entities"),
        };
        if (r.TryGetProperty("phases", out var ph))
            foreach (var e in ph.EnumerateArray())
                p.Phases.Add(new PhaseInfo
                {
                    Name = e.GetProperty("name").GetString(), Label = e.GetProperty("label").GetString(),
                    Start = e.GetProperty("start").GetDouble(), Len = e.GetProperty("len").GetDouble(),
                });
        if (r.TryGetProperty("frames", out var fr))
            foreach (var e in fr.EnumerateArray())
            {
                var a = e.EnumerateArray().Select(x => x.GetDouble()).ToArray();
                if (a.Length >= 3) p.Frames.Add(new Frame { T = a[0], Ms = a[1], Phase = (int)a[2], LuaMs = a.Length > 3 ? a[3] : 0 });
            }
        ReadWorkloads(r, p, false);
        if (!string.IsNullOrEmpty(serverJson))
        {
            using var sd = JsonDocument.Parse(serverJson);
            ReadWorkloads(sd.RootElement, p, true);
            if (sd.RootElement.TryGetProperty("phases", out var sp) && sp.ValueKind == JsonValueKind.Object)
                foreach (var e in sp.EnumerateObject())
                    if (e.Value.TryGetProperty("avgTickMs", out var t)) p.ServerTickMs[e.Name] = t.GetDouble();
        }
        if (p.Frames.Count == 0) p.Problem = "no frames recorded";
        else if (p.FocusLostFrames > p.Frames.Count * 0.02)
            p.Problem = $"the game window lost focus for {p.FocusLostFrames} frames (the engine slows an unfocused window down)";
        return p;
    }

    // workloads: [[name, calls, ms], ...] (util.TableToJSON writes a Lua sequence as an array)
    static void ReadWorkloads(JsonElement root, PassData p, bool server)
    {
        if (!root.TryGetProperty("workloads", out var wl) || wl.ValueKind != JsonValueKind.Array) return;
        foreach (var e in wl.EnumerateArray())
        {
            if (e.ValueKind != JsonValueKind.Array || e.GetArrayLength() < 3) continue;
            var a = e.EnumerateArray().ToArray();
            if (a[0].ValueKind != JsonValueKind.String) continue;
            p.Workloads.Add(new Workload { Name = a[0].GetString(), Server = server, Calls = (long)a[1].GetDouble(), Ms = a[2].GetDouble() });
        }
    }

    /// <summary>
    /// The game thread's samples per scene: running time by function (self and inclusive) and the
    /// time it waited, per frame. Each scene's window skips its first and last half second, since
    /// the marks are read from the console log up to a quarter second late.
    /// </summary>
    static List<SceneProfile> SceneProfiles(PassData p, ProfileData prof, List<ModInfo> mods, int pid, List<(string Scene, long Qpc)> marks)
    {
        var cap = new Capture { ProcessName = "gmod", Pid = pid, Modules = mods, Stacks = prof.Table.Stacks };
        var sym = new Symbolizer(cap);
        sym.Precompute();
        var game = prof.Samples.Where(s => s.Role == Pf.RoleGame).OrderBy(s => s.Qpc).ToList();
        double f = prof.QpcFrequency > 0 ? prof.QpcFrequency : Stopwatch.Frequency;
        var res = new List<SceneProfile>();
        for (int i = 0; i + 1 < marks.Count; i++)
        {
            if (!int.TryParse(marks[i].Scene, out int ph) || ph < 1 || ph > p.Phases.Count) continue;
            long a = marks[i].Qpc + (long)(0.5 * f), b = marks[i + 1].Qpc - (long)(0.5 * f);
            if (b <= a) continue;
            var win = game.Where(s => s.Qpc >= a && s.Qpc < b).ToList();
            if (win.Count < 50) continue;
            // frames in the window: the scene's frame rate times the window's length
            var sceneFrames = p.Frames.Where(fr => fr.Phase == ph).ToList();
            double sceneSec = sceneFrames.Sum(fr => fr.Ms) / 1000;
            int nFrames = Math.Max(1, (int)Math.Round(sceneFrames.Count * ((b - a) / f) / Math.Max(sceneSec, 1e-6)));
            double interval = (win[^1].Qpc - win[0].Qpc) * 1000.0 / f / Math.Max(1, win.Count - 1);
            var cpu = win.Where(s => ProfileReport.WaitKind(sym.Stack(s.Stack)) < 0).ToList();
            // Single player runs the server's tick on the game thread too. On a public server that work
            // runs on their machine, so it is counted apart and left out of the function lists.
            static bool InServer(Symbolizer.StackInfo si) => si.Frames != null && si.Frames.Any(fr => fr.StartsWith("server!", StringComparison.OrdinalIgnoreCase));
            var client = cpu.Where(s => !InServer(sym.Stack(s.Stack))).ToList();
            var hot = Analyzer.HotFunctions(client.Select(s => new Sample(0, (int)s.Tid, s.Stack)), sym, interval, nFrames);
            res.Add(new SceneProfile
            {
                Scene = p.Phases[ph - 1].Label, Frames = nFrames,
                CpuMsPerFrame = hot.cpuMsPerFrame,
                WaitMsPerFrame = Math.Round((win.Count - cpu.Count) * interval / nFrames, 2),
                ServerMsPerFrame = Math.Round((cpu.Count - client.Count) * interval / nFrames, 2),
                Self = hot.self.Take(25).Select(x => (x.s, x.ms)).ToList(),
                Inclusive = hot.inclusive.Take(40).Select(x => (x.s, x.ms)).ToList(),
                Callers = CallerPaths(client.Select(s => sym.Stack(s.Stack).Frames), hot.self.Take(12).Select(x => x.s), interval / nFrames),
                HotAddrs = HotAddresses(client.Select(s => (sym.Stack(s.Stack).Frames, LeafAddr(prof, s.Stack))), hot.self.Take(12).Select(x => x.s), mods, interval / nFrames),
            });
        }
        return res;
    }

    static ulong LeafAddr(ProfileData prof, int stack) => stack >= 0 && stack < prof.Table.Stacks.Count && prof.Table.Stacks[stack].Length > 0 ? prof.Table.Stacks[stack][0] : 0;

    /// <summary>For each of the given leaf functions, the instruction addresses its samples landed on, as module+offset, most time first.</summary>
    public static List<(string Fn, List<(string Addr, double Ms)> Addrs)> HotAddresses(IEnumerable<(string[] Frames, ulong Leaf)> samples, IEnumerable<string> leaves, List<ModInfo> mods, double msPerSample)
    {
        var want = leaves.ToHashSet();
        var by = new Dictionary<string, Dictionary<ulong, int>>();
        foreach (var (fr, leaf) in samples)
        {
            if (fr == null || fr.Length == 0 || leaf == 0 || !want.Contains(fr[^1])) continue;
            if (!by.TryGetValue(fr[^1], out var d)) by[fr[^1]] = d = new();
            d[leaf] = d.GetValueOrDefault(leaf) + 1;
        }
        string Name(ulong a)
        {
            foreach (var m in mods) if (a >= m.Base && a < m.End) return $"{Path.GetFileNameWithoutExtension(m.Path)}+{a - m.Base:X}";
            return $"{a:X}";
        }
        return leaves.Where(by.ContainsKey).Select(l => (l, by[l].OrderByDescending(kv => kv.Value).Take(8)
            .Select(kv => (Name(kv.Key), Math.Round(kv.Value * msPerSample, 3))).ToList())).ToList();
    }

    /// <summary>For each of the given leaf functions, its most common call paths (the six frames above it, nearest first).</summary>
    public static List<(string Fn, List<(string Path, double Ms)> Paths)> CallerPaths(IEnumerable<string[]> stacks, IEnumerable<string> leaves, double msPerSample)
    {
        var want = leaves.ToHashSet();
        var paths = new Dictionary<string, Dictionary<string, int>>();
        foreach (var fr in stacks)
        {
            if (fr == null || fr.Length == 0 || !want.Contains(fr[^1])) continue;
            var up = new List<string>();
            for (int i = fr.Length - 2; i >= 0 && up.Count < 6; i--) if (up.Count == 0 || up[^1] != fr[i]) up.Add(fr[i]);
            string key = string.Join(" < ", up);
            if (!paths.TryGetValue(fr[^1], out var d)) paths[fr[^1]] = d = new();
            d[key] = d.GetValueOrDefault(key) + 1;
        }
        return leaves.Where(paths.ContainsKey).Select(l => (l, paths[l].OrderByDescending(kv => kv.Value).Take(4)
            .Select(kv => (kv.Key, Math.Round(kv.Value * msPerSample, 3))).ToList())).ToList();
    }

    /// <summary>The first Lua error the test script raised, from the game's console log, or null.</summary>
    public static string ScenarioLuaError(string consoleText)
    {
        var lines = consoleText.Split('\n');
        for (int i = 0; i < lines.Length; i++)
        {
            var l = lines[i].Trim();
            if (l.Contains("gt64_stress", StringComparison.OrdinalIgnoreCase) &&
                (l.StartsWith("[ERROR]") || l.Contains("attempt to") || l.Contains("bad argument") || l.Contains("stack overflow")))
                return l.Length > 220 ? l[..220] : l;
        }
        return null;
    }

    public static List<Stats> PhaseStats(PassData p) =>
        Enumerable.Range(1, p.Phases.Count).Select(i => Compute(p.Frames.Where(f => f.Phase == i))).ToList();

    // ---------------------------------------------------------------- the run

    public static int Run(Opts o)
    {
        string game = o.Get("game") ?? FindGameDir();
        if (game == null || !File.Exists(Path.Combine(game, "gmod_win64.exe")))
        {
            Console.WriteLine("Garry's Mod was not found; pass --game \"<GarrysMod folder>\".");
            return 2;
        }
        string launcher = Path.Combine(game, "gthruster64", "gthruster64-launcher.exe");
        var modes = (o.Get("modes") ?? "stock,addon").Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries)
                    .Where(m => m == "stock" || m == "addon").Distinct().ToList();
        if (modes.Count == 0) { Console.WriteLine("--modes takes stock, addon or both."); return 1; }
        if (!File.Exists(launcher))
        {
            Console.WriteLine($"The gThruster64 launcher is not installed in {Path.Combine(game, "gthruster64")}; install gThruster64 first.");
            return 2;
        }
        if (Injector.FindGame() != null) { Console.WriteLine("Close Garry's Mod first: the stress test starts it itself."); return 2; }

        string map = o.Get("map") ?? DefaultMap;
        if (!MapInstalled(game, map))
        {
            Console.WriteLine($"Map {map} is not installed (not in garrysmod/maps nor in a subscribed workshop addon); using {FallbackMap}.");
            map = FallbackMap;
        }
        bool quick = o.Get("quick") != null;
        int scored = quick ? 1 : Math.Max(1, (int)o.Double("passes", 2));
        bool warmup = !quick && o.Get("no-warmup") == null;
        int perMode = scored + (warmup ? 1 : 0);

        string name = o.Get("name") ?? "stress-" + DateTime.Now.ToString("yyyyMMdd-HHmmss");
        string outDir = Path.Combine(Bench.CapturesDir(), name);
        Directory.CreateDirectory(outDir);
        string data = Path.Combine(game, "garrysmod", "data", "gt64stress");
        string addon = Path.Combine(game, "garrysmod", "addons", "gt64_stress");

        Console.WriteLine($"gThruster64 stress test: {map}, {string.Join(" and ", modes)}, {perMode} pass(es) each" +
                          (warmup ? " (the first of each is a warm-up)" : "") + $", about {perMode * modes.Count * 3} minutes.");
        Console.WriteLine("Leave the game window in front and don't touch the mouse or keyboard until it finishes.");

        var passes = new List<PassData>();
        InstallScenario(addon);
        try
        {
            for (int round = 0; round < perMode; round++)
                foreach (var mode in modes)
                {
                    string id = $"{name}-{mode}-{round + 1}";
                    Console.Write($"  pass {round + 1}/{perMode} {mode,-5} ... ");
                    var p = RunPass(game, launcher, data, map, mode, id, TimeSpan.FromMinutes(o.Double("timeout-min", 12)),
                                    o.Get("profile") != null && mode == "addon");
                    p.Pass = round + 1;
                    p.Warmup = warmup && round == 0;
                    passes.Add(p);
                    var all = Compute(p.Frames);
                    Console.WriteLine(p.Problem != null && p.Frames.Count == 0 ? "FAILED: " + p.Problem
                        : $"{all.AvgFps:0.0} fps avg, {all.Low1:0.0} 1% low{(p.Warmup ? " (warm-up)" : "")}{(p.Problem != null ? "  [not valid: " + p.Problem + "]" : "")}");
                    foreach (var kind in new[] { "result", "server" })
                    {
                        var f = Path.Combine(data, $"{kind}_{id}.json");
                        if (File.Exists(f)) { File.Copy(f, Path.Combine(outDir, $"{kind}_{id}.json"), true); TryDelete(f); }
                    }
                }
        }
        catch (Exception e) { Console.WriteLine("stopped: " + e.Message); }
        finally
        {
            TryDelete(Path.Combine(data, "run.json"));
            if (o.Get("keep-addon") == null) try { Directory.Delete(addon, true); } catch { }
        }

        if (!passes.Any(p => p.Phases.Count > 0 && p.Frames.Count > 0))
        {
            Console.WriteLine("no pass finished, so there is no report.");
            return 2;
        }
        var html = Path.Combine(outDir, name + ".html");
        File.WriteAllText(html, Report(passes, name, SystemInfo()));
        File.WriteAllText(Path.Combine(outDir, name + ".json"), Summary(passes));
        if (passes.FirstOrDefault(x => x.Profile.Count > 0) is PassData pp)
        {
            var pt = new StringBuilder();
            foreach (var sc in pp.Profile)
            {
                pt.AppendLine($"== {sc.Scene}: client {sc.CpuMsPerFrame:0.00} ms, local server {sc.ServerMsPerFrame:0.00} ms (left out below), waiting {sc.WaitMsPerFrame:0.00} ms per frame ({sc.Frames} frames)");
                pt.AppendLine("  self:"); foreach (var (fn, ms) in sc.Self) pt.AppendLine($"    {ms,7:0.000}  {fn}");
                pt.AppendLine("  inclusive:"); foreach (var (fn, ms) in sc.Inclusive) pt.AppendLine($"    {ms,7:0.000}  {fn}");
                pt.AppendLine("  hottest instructions of the top self functions:");
                foreach (var (fn, addrs) in sc.HotAddrs)
                    pt.AppendLine($"    {fn}: " + string.Join(", ", addrs.Select(x => $"{x.Addr} {x.Ms:0.000}")));
                pt.AppendLine("  callers of the top self functions:");
                foreach (var (fn, paths) in sc.Callers)
                {
                    pt.AppendLine($"    {fn}");
                    foreach (var (path, ms) in paths) pt.AppendLine($"      {ms,7:0.000}  < {path}");
                }
            }
            File.WriteAllText(Path.Combine(outDir, name + ".profile.txt"), pt.ToString());
        }
        Console.WriteLine();
        Console.WriteLine(Text(passes));
        Console.WriteLine($"report: {html}");
        if (o.Get("no-open") == null) try { Process.Start(new ProcessStartInfo(html) { UseShellExecute = true }); } catch { }
        return 0;
    }

    // The game starts at the main menu: a map on the command line loads before Steam has mounted
    // the workshop addons, so a workshop map is not found yet. The console log (-condebug, on in
    // both modes) says when every addon is mounted; then the map command goes to the game's
    // window as WM_COPYDATA, which the engine runs as console input (as Hammer's -hijack does).
    static PassData RunPass(string game, string launcher, string data, string map, string mode, string id, TimeSpan timeout, bool profile = false)
    {
        ProfileReader prof = null; ProfileData profData = null; List<ModInfo> mods = null;
        var marks = new List<(string Scene, long Qpc)>();
        Directory.CreateDirectory(data);
        string result = Path.Combine(data, $"result_{id}.json"), server = Path.Combine(data, $"server_{id}.json");
        TryDelete(result); TryDelete(server);
        File.WriteAllText(Path.Combine(data, "run.json"), JsonSerializer.Serialize(new { id, mode }));
        string log = Path.Combine(game, "garrysmod", "console.log");
        long logAt = File.Exists(log) ? new FileInfo(log).Length : 0;

        var psi = new ProcessStartInfo(launcher) { UseShellExecute = false, WorkingDirectory = Path.GetDirectoryName(launcher) };
        foreach (var a in new[] { Path.Combine(game, "gmod_win64.exe"), "-novid", "-condebug" }) psi.ArgumentList.Add(a);
        psi.Environment["GT64_LAUNCH"] = mode == "addon" ? "on" : "off";
        using var l = Process.Start(psi);
        var sw = Stopwatch.StartNew();
        Process g = null;
        var console = new StringBuilder();
        TimeSpan? mountedAt = null, sentAt = null, windowAt = null;
        int sends = 0;
        string command = $"maxplayers 1; gamemode sandbox; map {map}";
        while (sw.Elapsed < timeout && !File.Exists(result))
        {
            Thread.Sleep(250);
            g ??= Injector.FindGame();
            if (g == null) { if (l.HasExited) break; continue; }
            if (g.HasExited) break;
            KeepInFront(g.Id);
            var chunk = ReadNew(log, ref logAt);
            console.Append(chunk);
            var text = console.ToString();
            if (profile)
            {
                // scene marks: read within a quarter second of the scenario printing them
                foreach (System.Text.RegularExpressions.Match m in System.Text.RegularExpressions.Regex.Matches(chunk, @"gt64s: scene (\w+)"))
                    marks.Add((m.Groups[1].Value, Stopwatch.GetTimestamp()));
                if (prof == null && text.Contains("gt64s: play area"))
                {
                    prof = ProfileReader.Open(g.Id, out var why);
                    if (prof != null) { profData = new ProfileData(); mods = ProfileReport.Modules(g.Id); prof.Start(); }
                    else { Console.Write($"(no profile: {why}) "); profile = false; }
                }
                if (prof != null) prof.Poll(profData);
            }
            var wnd = EngineWindow(g.Id);
            if (wnd != IntPtr.Zero) windowAt ??= sw.Elapsed;
            if (mountedAt == null && AllAddonsMounted(text)) mountedAt = sw.Elapsed;
            // no mount line (no workshop addons): go 30 s after the window appears
            bool ready = mountedAt != null ? sw.Elapsed - mountedAt > TimeSpan.FromSeconds(4)
                                           : windowAt != null && sw.Elapsed - windowAt > TimeSpan.FromSeconds(30);
            bool loading = text.Contains("Map: " + map, StringComparison.OrdinalIgnoreCase);
            if (ready && wnd != IntPtr.Zero && !loading && (sentAt == null || (sw.Elapsed - sentAt > TimeSpan.FromSeconds(90) && sends < 3)))
            {
                if (SendConsole(wnd, command)) { sentAt = sw.Elapsed; sends++; Console.Write(sends == 1 ? "map ... " : "map again ... "); }
            }
        }
        if (prof != null)
        {
            try { prof.Poll(profData); prof.Stop(); if (g != null && !g.HasExited) { var m2 = ProfileReport.Modules(g.Id); if (m2.Count > 0) mods = m2; } } catch { }
            prof.Dispose();
        }
        // GMod blocks "quit" from Lua (game.ConsoleCommand), so the runner closes the game through
        // the engine's console input once the result is written; it is killed only if that fails
        Thread.Sleep(2500);    // the server writes its own result when the client reports done
        if (g != null && !g.HasExited && EngineWindow(g.Id) is var qw && qw != IntPtr.Zero) SendConsole(qw, "quit");
        var deadline = DateTime.Now.AddSeconds(25);
        while (Injector.FindGame() is Process left && DateTime.Now < deadline) { left.Dispose(); Thread.Sleep(500); }
        if (Injector.FindGame() is Process stuck) { try { stuck.Kill(); stuck.WaitForExit(10000); } catch { } }
        try { if (!l.HasExited) l.WaitForExit(10000); } catch { }

        if (!File.Exists(result))
        {
            string why = sends == 0 ? "the map command was never sent (the game window or the addon mount was not seen)"
                       : !console.ToString().Contains("Map: " + map, StringComparison.OrdinalIgnoreCase) ? $"the map did not start after {sends} map command(s)"
                       : "the game closed before the scenario finished (closed by hand or crashed; see garrysmod/console.log)";
            return new PassData { Id = id, Mode = mode, Map = map, Problem = why };
        }
        // the result file may still be being written as the game quits
        string json = null;
        for (int i = 0; i < 20 && json == null; i++) { try { json = File.ReadAllText(result); JsonDocument.Parse(json).Dispose(); } catch { json = null; Thread.Sleep(250); } }
        var p = json != null ? Parse(json, File.Exists(server) ? File.ReadAllText(server) : null)
                             : new PassData { Id = id, Mode = mode, Map = map, Problem = "the result file could not be read" };
        p.Mode = mode;
        if (profData != null && mods != null && marks.Count > 1)
            try { p.Profile = SceneProfiles(p, profData, mods, g?.Id ?? 0, marks); } catch (Exception ex) { Console.Write($"(profile failed: {ex.Message}) "); }
        if (ScenarioLuaError(console.ToString()) is string err)
            p.Problem = "Lua error in the test script: " + err;
        return p;
    }

    /// <summary>True once the log's last mount line says every workshop addon is mounted ("Mounted 7 of 7").</summary>
    public static bool AllAddonsMounted(string consoleText)
    {
        var ms = System.Text.RegularExpressions.Regex.Matches(consoleText, @"Mounted (\d+) of (\d+) workshop addons!");
        if (ms.Count == 0) return false;
        var last = ms[^1];
        return last.Groups[1].Value == last.Groups[2].Value;
    }

    static string ReadNew(string path, ref long at)
    {
        try
        {
            using var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            if (f.Length < at) at = 0;                  // the log was started over
            if (f.Length == at) return "";
            f.Position = at;
            var buf = new byte[f.Length - at];
            int n = f.Read(buf, 0, buf.Length);
            at += n;
            return Encoding.UTF8.GetString(buf, 0, n);
        }
        catch { return ""; }
    }

    static IntPtr EngineWindow(int pid)
    {
        IntPtr found = IntPtr.Zero;
        var cls = new StringBuilder(64);
        EnumWindows((h, _) =>
        {
            GetWindowThreadProcessId(h, out var p);
            if (p == pid && GetClassName(h, cls, cls.Capacity) > 0 && cls.ToString() == "Valve001") { found = h; return false; }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    static bool SendConsole(IntPtr wnd, string command)
    {
        var bytes = Encoding.ASCII.GetBytes(command + "\0");
        var mem = Marshal.AllocHGlobal(bytes.Length);
        try
        {
            Marshal.Copy(bytes, 0, mem, bytes.Length);
            var cds = new COPYDATASTRUCT { dwData = IntPtr.Zero, cbData = bytes.Length, lpData = mem };
            return SendMessageTimeout(wnd, 0x004A, IntPtr.Zero, ref cds, 0x0002, 5000, out var r) != IntPtr.Zero && r != IntPtr.Zero;
        }
        finally { Marshal.FreeHGlobal(mem); }
    }

    [StructLayout(LayoutKind.Sequential)] struct COPYDATASTRUCT { public IntPtr dwData; public int cbData; public IntPtr lpData; }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr h, StringBuilder s, int n);
    [DllImport("user32.dll")] static extern IntPtr SendMessageTimeout(IntPtr h, int msg, IntPtr w, ref COPYDATASTRUCT l, int flags, int ms, out IntPtr result);

    static void InstallScenario(string addon)
    {
        Directory.CreateDirectory(Path.Combine(addon, "lua", "autorun"));
        using (var s = Assembly.GetExecutingAssembly().GetManifestResourceStream("gt64_stress.lua"))
        using (var f = File.Create(Path.Combine(addon, "lua", "autorun", "gt64_stress.lua"))) s.CopyTo(f);
        File.WriteAllText(Path.Combine(addon, "addon.json"), "{\n\t\"title\": \"gThruster64 stress test\",\n\t\"type\": \"tool\",\n\t\"tags\": [\"fun\"],\n\t\"ignore\": []\n}\n");
    }

    public static bool MapInstalled(string game, string map)
    {
        if (File.Exists(Path.Combine(game, "garrysmod", "maps", map + ".bsp"))) return true;
        string ws = Path.GetFullPath(Path.Combine(game, "..", "..", "workshop", "content", "4000"));
        if (!Directory.Exists(ws)) return false;
        var needle = Encoding.ASCII.GetBytes("maps/" + map + ".bsp");
        foreach (var gma in Directory.EnumerateFiles(ws, "*.gma", SearchOption.AllDirectories))
        {
            try
            {
                // the file list is in the header, before the file contents
                using var f = File.OpenRead(gma);
                var head = new byte[Math.Min(f.Length, 1 << 20)];
                int n = f.Read(head, 0, head.Length);
                if (head.AsSpan(0, n).IndexOf(needle) >= 0) return true;
            }
            catch { }
        }
        return false;
    }

    static string FindGameDir()
    {
        var here = AppContext.BaseDirectory.TrimEnd('\\', '/');
        var parent = Path.GetDirectoryName(here);
        if (parent != null && File.Exists(Path.Combine(parent, "gmod_win64.exe"))) return parent;
        var std = @"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod";
        return File.Exists(Path.Combine(std, "gmod_win64.exe")) ? std : null;
    }

    static void TryDelete(string f) { try { File.Delete(f); } catch { } }

    // The engine slows an unfocused window to 20 fps; keep the game in front during the pass.
    static void KeepInFront(int pid)
    {
        IntPtr best = IntPtr.Zero; long area = 0;
        EnumWindows((h, _) =>
        {
            GetWindowThreadProcessId(h, out var p);
            if (p == pid && IsWindowVisible(h) && GetWindowRect(h, out var r))
            {
                long a = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
                if (a > area) { area = a; best = h; }
            }
            return true;
        }, IntPtr.Zero);
        if (best == IntPtr.Zero || GetForegroundWindow() == best) return;
        keybd_event(0x12, 0, 0, UIntPtr.Zero);          // Alt down/up: lets this process hand over the foreground
        keybd_event(0x12, 0, 2, UIntPtr.Zero);
        SetForegroundWindow(best);
    }

    delegate bool EnumWindowsProc(IntPtr h, IntPtr l);
    [StructLayout(LayoutKind.Sequential)] struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumWindowsProc f, IntPtr l);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);

    public static Dictionary<string, string> SystemInfo()
    {
        var d = new Dictionary<string, string>();
        try
        {
            using var k = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(@"HARDWARE\DESCRIPTION\System\CentralProcessor\0");
            d["CPU"] = (k?.GetValue("ProcessorNameString") as string)?.Trim() ?? "";
        }
        catch { }
        d["Threads"] = Environment.ProcessorCount.ToString(CultureInfo.InvariantCulture);
        try
        {
            using var c = Microsoft.Win32.Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}");
            var gpus = new List<string>();
            foreach (var n in c?.GetSubKeyNames() ?? Array.Empty<string>())
            {
                try { using var s = c.OpenSubKey(n); if (s?.GetValue("DriverDesc") is string g && !gpus.Contains(g) && !g.Contains("Basic", StringComparison.OrdinalIgnoreCase)) gpus.Add(g); } catch { }
            }
            d["GPU"] = string.Join(", ", gpus);
        }
        catch { }
        d["Memory"] = $"{GC.GetGCMemoryInfo().TotalAvailableMemoryBytes / (1024.0 * 1024 * 1024):0} GB";
        d["Windows"] = Environment.OSVersion.Version.ToString();
        return d;
    }

    // ---------------------------------------------------------------- results

    public sealed class ModeResult
    {
        public string Mode;
        public List<PassData> Scored = new();
        public List<Stats> Phases = new();          // median over the scored passes, per phase
        public Stats All;                            // median over the scored passes, whole run
        public double Score;
        public Dictionary<string, double> ServerTickMs = new();
    }

    public static List<ModeResult> Results(List<PassData> passes)
    {
        var res = new List<ModeResult>();
        foreach (var mode in new[] { "stock", "addon" })
        {
            var mine = passes.Where(p => p.Mode == mode && p.Frames.Count > 0).ToList();
            if (mine.Count == 0) continue;
            var scored = mine.Where(p => !p.Warmup && p.Problem == null).ToList();
            if (scored.Count == 0) scored = mine.Where(p => p.Problem == null).ToList();
            if (scored.Count == 0) scored = mine;
            var m = new ModeResult { Mode = mode, Scored = scored };
            int nPh = scored.Max(p => p.Phases.Count);
            var per = scored.Select(PhaseStats).ToList();
            for (int i = 0; i < nPh; i++) m.Phases.Add(MedianStats(per.Where(x => i < x.Count).Select(x => x[i])));
            m.All = MedianStats(scored.Select(p => Compute(p.Frames)));
            m.Score = Median(per.Select(Score));
            foreach (var k in scored.SelectMany(p => p.ServerTickMs.Keys).Distinct())
                m.ServerTickMs[k] = Median(scored.Where(p => p.ServerTickMs.ContainsKey(k)).Select(p => p.ServerTickMs[k]));
            res.Add(m);
        }
        return res;
    }

    static Stats MedianStats(IEnumerable<Stats> s)
    {
        var l = s.ToList();
        return new Stats
        {
            Frames = (int)Median(l.Select(x => (double)x.Frames)), Seconds = Median(l.Select(x => x.Seconds)),
            AvgFps = Median(l.Select(x => x.AvgFps)), Low1 = Median(l.Select(x => x.Low1)), Low01 = Median(l.Select(x => x.Low01)),
            P50Ms = Median(l.Select(x => x.P50Ms)), P99Ms = Median(l.Select(x => x.P99Ms)), MaxMs = Median(l.Select(x => x.MaxMs)),
            LuaMs = Median(l.Select(x => x.LuaMs)), Stutters = Median(l.Select(x => x.Stutters)),
        };
    }

    static string Label(string mode) => mode == "addon" ? "gThruster64" : "Stock";
    static string Pct(double a, double b) => a > 0 ? ((b - a) / a * 100).ToString("+0;-0;0", CultureInfo.InvariantCulture) + "%" : "";

    public static string Text(List<PassData> passes)
    {
        var res = Results(passes);
        var sb = new StringBuilder();
        var phases = passes.First(p => p.Phases.Count > 0).Phases;
        sb.AppendLine($"{"",-16}" + string.Join("", res.Select(r => $"{Label(r.Mode),22}")));
        sb.AppendLine($"{"Score",-16}" + string.Join("", res.Select(r => $"{r.Score,22:0}")));
        sb.AppendLine($"{"Average FPS",-16}" + string.Join("", res.Select(r => $"{r.All.AvgFps,22:0.0}")));
        sb.AppendLine($"{"1% low FPS",-16}" + string.Join("", res.Select(r => $"{r.All.Low1,22:0.0}")));
        sb.AppendLine($"{"0.1% low FPS",-16}" + string.Join("", res.Select(r => $"{r.All.Low01,22:0.0}")));
        for (int i = 0; i < phases.Count; i++)
            sb.AppendLine($"{phases[i].Label,-16}" + string.Join("", res.Select(r => i < r.Phases.Count ? $"{r.Phases[i].AvgFps,14:0.0} / {r.Phases[i].Low1,5:0.0}" : "")));
        if (res.Count == 2) sb.AppendLine($"gThruster64 vs stock: score {Pct(res[0].Score, res[1].Score)}, average FPS {Pct(res[0].All.AvgFps, res[1].All.AvgFps)}, 1% low {Pct(res[0].All.Low1, res[1].All.Low1)}");
        return sb.ToString();
    }

    public static string Summary(List<PassData> passes)
    {
        var res = Results(passes);
        return JsonSerializer.Serialize(new
        {
            results = res.Select(r => new
            {
                mode = r.Mode, score = r.Score, all = r.All, serverTickMs = r.ServerTickMs,
                phases = r.Phases.Select((s, i) => new { name = passes.First(p => p.Phases.Count > i).Phases[i].Name, stats = s }),
            }),
            passes = passes.Select(p => new { p.Id, p.Mode, p.Pass, p.Warmup, p.Problem, p.Map, p.Width, p.Height, all = Compute(p.Frames) }),
        }, new JsonSerializerOptions { WriteIndented = true, IncludeFields = true });
    }

    // ---------------------------------------------------------------- HTML report

    static string H(string s) => System.Net.WebUtility.HtmlEncode(s ?? "");
    static string F(double v, string f = "0.0") => v.ToString(f, CultureInfo.InvariantCulture);

    public static string Report(List<PassData> passes, string name, Dictionary<string, string> sys)
    {
        var res = Results(passes);
        var first = passes.FirstOrDefault(p => p.Phases.Count > 0) ?? passes[0];
        var phases = first.Phases;
        var stock = res.FirstOrDefault(r => r.Mode == "stock");
        var addon = res.FirstOrDefault(r => r.Mode == "addon");
        var sb = new StringBuilder();
        sb.Append("""
<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>gThruster64 stress test</title>
<style>
:root { color-scheme: dark; --surface-0:#111111; --surface-1:#191919; --surface-2:#222222; --line:#333333;
  --text-primary:#efefef; --text-secondary:#9c9c9c; --series-addon:#338ced; --series-stock:#e76624; --good:#0aac23; --bad:#eb6263; }
* { box-sizing: border-box; }
body { margin:0; background:var(--surface-0); color:var(--text-primary); font:15px/1.5 "Segoe UI", system-ui, sans-serif; }
main { max-width: 1120px; margin: 0 auto; padding: 32px 24px 64px; }
h1 { font-size: 28px; margin: 0 0 4px; letter-spacing: .01em; }
h2 { font-size: 18px; margin: 40px 0 12px; }
.sub { color: var(--text-secondary); margin: 0 0 24px; }
.cards { display:grid; grid-template-columns: repeat(auto-fit, minmax(260px,1fr)); gap:16px; }
.card { background:var(--surface-1); border:1px solid var(--line); border-radius:10px; padding:20px 22px; }
.card .who { display:flex; align-items:center; gap:8px; color:var(--text-secondary); font-size:14px; }
.swatch { width:12px; height:12px; border-radius:3px; display:inline-block; }
.score { font-size:52px; font-weight:700; line-height:1.1; margin:6px 0 2px; font-variant-numeric: tabular-nums; }
.kpis { display:grid; grid-template-columns: repeat(3,1fr); gap:8px; margin-top:12px; }
.kpi b { display:block; font-size:20px; font-variant-numeric: tabular-nums; }
.kpi span { color:var(--text-secondary); font-size:12px; }
.delta { font-size:44px; font-weight:700; }
.up { color: var(--good); } .down { color: var(--bad); }
.chart { background:var(--surface-1); border:1px solid var(--line); border-radius:10px; padding:16px; position:relative; }
.legend { display:flex; gap:18px; color:var(--text-secondary); font-size:13px; margin: 0 0 8px 4px; }
.legend span { display:flex; align-items:center; gap:6px; }
svg text { fill: var(--text-secondary); font-size: 12px; }
svg .val { fill: var(--text-primary); font-size: 12px; font-variant-numeric: tabular-nums; }
.tip { position:absolute; pointer-events:none; background:var(--surface-2); border:1px solid var(--line); border-radius:6px; padding:6px 10px;
  font-size:13px; white-space:nowrap; display:none; z-index:2; }
table { width:100%; border-collapse:collapse; font-variant-numeric: tabular-nums; }
th, td { text-align:right; padding:7px 10px; border-bottom:1px solid var(--line); }
th:first-child, td:first-child { text-align:left; }
th { color:var(--text-secondary); font-weight:600; font-size:13px; }
.muted { color: var(--text-secondary); }
.warn { color: var(--bad); }
.grid2 { display:grid; grid-template-columns: 1fr 1fr; gap:16px; }
@media (max-width: 820px) { .grid2 { grid-template-columns: 1fr; } }
</style></head><body><main>
""");
        sb.Append($"<h1>Garry's Mod stress test</h1><p class=\"sub\">{H(first.Map)} · {first.Width}×{first.Height} · {DateTime.Now:yyyy-MM-dd HH:mm} · {H(name)}</p>");

        // headline cards
        sb.Append("<div class=\"cards\">");
        foreach (var r in res)
        {
            string col = r.Mode == "addon" ? "var(--series-addon)" : "var(--series-stock)";
            sb.Append($"<div class=\"card\"><div class=\"who\"><i class=\"swatch\" style=\"background:{col}\"></i>{Label(r.Mode)}</div>");
            sb.Append($"<div class=\"score\">{F(r.Score, "0")}</div><div class=\"muted\">score</div><div class=\"kpis\">");
            sb.Append($"<div class=\"kpi\"><b>{F(r.All.AvgFps)}</b><span>average FPS</span></div>");
            sb.Append($"<div class=\"kpi\"><b>{F(r.All.Low1)}</b><span>1% low FPS</span></div>");
            sb.Append($"<div class=\"kpi\"><b>{F(r.All.Low01)}</b><span>0.1% low FPS</span></div></div></div>");
        }
        if (stock != null && addon != null)
        {
            double d = stock.Score > 0 ? (addon.Score - stock.Score) / stock.Score * 100 : 0;
            sb.Append($"<div class=\"card\"><div class=\"who\">gThruster64 against stock</div><div class=\"delta {(d >= 0 ? "up" : "down")}\">{(d >= 0 ? "▲ " : "▼ ")}{F(Math.Abs(d), "0")}%</div>");
            sb.Append("<div class=\"kpis\">");
            sb.Append($"<div class=\"kpi\"><b>{Pct(stock.All.AvgFps, addon.All.AvgFps)}</b><span>average FPS</span></div>");
            sb.Append($"<div class=\"kpi\"><b>{Pct(stock.All.Low1, addon.All.Low1)}</b><span>1% low</span></div>");
            sb.Append($"<div class=\"kpi\"><b>{Pct(stock.All.Low01, addon.All.Low01)}</b><span>0.1% low</span></div></div></div>");
        }
        sb.Append("</div>");

        // per-scene charts
        sb.Append("<h2>Average FPS per scene</h2>");
        sb.Append(BarChart(res, phases, s => s.AvgFps, "fps", "avg"));
        sb.Append("<h2>1% low FPS per scene</h2>");
        sb.Append(BarChart(res, phases, s => s.Low1, "fps", "low"));
        sb.Append("<h2>Frame time over the run</h2>");
        sb.Append(LineChart(res, phases));

        // table view
        sb.Append("<h2>All numbers</h2><div class=\"chart\"><table><tr><th>Scene</th>");
        foreach (var r in res) sb.Append($"<th>{Label(r.Mode)} avg</th><th>1% low</th><th>0.1% low</th><th>p99 ms</th><th>Lua ms/frame</th><th>server tick ms</th>");
        sb.Append("</tr>");
        for (int i = 0; i < phases.Count; i++)
        {
            sb.Append($"<tr><td>{H(phases[i].Label)}</td>");
            foreach (var r in res)
            {
                var s = i < r.Phases.Count ? r.Phases[i] : new Stats();
                string tick = r.ServerTickMs.TryGetValue(phases[i].Name, out var tk) ? F(tk, "0.00") : "–";
                sb.Append($"<td>{F(s.AvgFps)}</td><td>{F(s.Low1)}</td><td>{F(s.Low01)}</td><td>{F(s.P99Ms, "0.0")}</td><td>{F(s.LuaMs, "0.00")}</td><td>{tick}</td>");
            }
            sb.Append("</tr>");
        }
        sb.Append("<tr><td><b>Whole run</b></td>");
        foreach (var r in res) sb.Append($"<td><b>{F(r.All.AvgFps)}</b></td><td><b>{F(r.All.Low1)}</b></td><td><b>{F(r.All.Low01)}</b></td><td>{F(r.All.P99Ms)}</td><td>{F(r.All.LuaMs, "0.00")}</td><td></td>");
        sb.Append("</tr></table></div>");

        // Lua workloads: each one's calls and time, median over the scored passes
        var wnames = res.SelectMany(r => r.Scored.SelectMany(p => p.Workloads)).Select(w => (w.Name, w.Server)).Distinct().ToList();
        if (wnames.Count > 0)
        {
            sb.Append("<h2>Lua workloads</h2><div class=\"chart\"><table><tr><th>Workload</th><th>Realm</th>");
            foreach (var r in res) sb.Append($"<th>{Label(r.Mode)} calls</th><th>ms total</th><th>µs per call</th>");
            sb.Append("</tr>");
            foreach (var (wname, server) in wnames)
            {
                sb.Append($"<tr><td>{H(wname)}</td><td>{(server ? "server" : "client")}</td>");
                foreach (var r in res)
                {
                    var ws = r.Scored.Select(p => p.Workloads.FirstOrDefault(w => w.Name == wname && w.Server == server)).Where(w => w != null).ToList();
                    if (ws.Count == 0) { sb.Append("<td>–</td><td>–</td><td>–</td>"); continue; }
                    double calls = Median(ws.Select(w => (double)w.Calls)), ms = Median(ws.Select(w => w.Ms));
                    sb.Append($"<td>{F(calls, "0")}</td><td>{F(ms, "0.0")}</td><td>{(calls > 0 ? F(ms * 1000 / calls, "0.0") : "–")}</td>");
                }
                sb.Append("</tr>");
            }
            sb.Append("</table></div>");
        }

        // profile of the gThruster64 pass, per scene
        if (passes.FirstOrDefault(x => x.Profile.Count > 0) is PassData pp)
        {
            sb.Append("<h2>Where the game thread goes (gThruster64 pass, sampled at 1 kHz)</h2>");
            foreach (var sc in pp.Profile)
            {
                sb.Append($"<div class=\"chart\"><p><b>{H(sc.Scene)}</b> · client {F(sc.CpuMsPerFrame, "0.00")} ms, local server {F(sc.ServerMsPerFrame, "0.00")} ms (not in the tables: on a public server it runs on their machine), waiting {F(sc.WaitMsPerFrame, "0.00")} ms per frame</p>");
                sb.Append("<table><tr><th style=\"text-align:left\">Self (ms/frame)</th><th></th><th style=\"text-align:left\">Inclusive (ms/frame)</th><th></th></tr>");
                for (int i = 0; i < 20; i++)
                {
                    string c(List<(string Fn, double Ms)> l) => i < l.Count ? $"<td style=\"text-align:left\">{H(l[i].Fn)}</td><td>{F(l[i].Ms, "0.00")}</td>" : "<td></td><td></td>";
                    sb.Append($"<tr>{c(sc.Self)}{c(sc.Inclusive)}</tr>");
                }
                sb.Append("</table></div>");
            }
        }

        // passes
        sb.Append("<h2>Passes</h2><div class=\"chart\"><table><tr><th>Pass</th><th>Mode</th><th>Average FPS</th><th>1% low</th><th>0.1% low</th><th>Stutters/min (&gt;50 ms)</th><th>Status</th></tr>");
        foreach (var p in passes)
        {
            var a = Compute(p.Frames);
            string status = p.Problem != null ? $"<span class=\"warn\">not scored: {H(p.Problem)}</span>" : p.Warmup ? "<span class=\"muted\">warm-up, not scored</span>" : "scored";
            sb.Append($"<tr><td>{p.Pass}</td><td>{Label(p.Mode)}</td><td>{F(a.AvgFps)}</td><td>{F(a.Low1)}</td><td>{F(a.Low01)}</td><td>{F(a.Stutters)}</td><td>{status}</td></tr>");
        }
        sb.Append("</table></div>");

        // method
        sb.Append("<h2>How this was measured</h2><div class=\"chart\"><p>");
        sb.Append($"Single player on {H(first.Map)}. Each pass loads the map, waits for it to settle, then runs the same {F(phases.Sum(p => p.Len), "0")} s timeline: ");
        sb.Append(string.Join(", ", phases.Select(p => $"{H(p.Label)} ({F(p.Len, "0")} s)")));
        sb.Append(". The camera flies a fixed path; props, vehicles, NPCs, Lua load in the shape of a busy RP server's addons (scripted entities drawn from Lua, vehicle lights, lens flares, window rain, precipitation, a chatbox, eye targets, legs, car effects, derma, 3D2D panels, hooks, timers, sql, net tables, NW vars, traces, entity scans; each listed under Lua workloads) and explosions are added in the same order with the same seed every time. ");
        sb.Append("Every frame's time is recorded in the game. Passes alternate between stock and gThruster64; the first pass of each is a warm-up. Each figure is the median of the scored passes. ");
        sb.Append("Score = 10 × (0.7 × geometric mean of the scenes' average FPS + 0.3 × geometric mean of their 1% lows). ");
        sb.Append("Lua ms/frame is the time the test's own client hooks take per frame; server tick ms is the spacing of server ticks.</p><table>");
        foreach (var kv in sys) sb.Append($"<tr><td>{H(kv.Key)}</td><td style=\"text-align:left\">{H(kv.Value)}</td></tr>");
        sb.Append($"<tr><td>Garry's Mod</td><td style=\"text-align:left\">{H(first.GmodVersion)} {H(first.Branch)} · {H(first.Jit)}</td></tr></table></div>");

        sb.Append("""
<script>
document.querySelectorAll('.chart[data-tip]').forEach(ch => {
  const tip = ch.querySelector('.tip');
  ch.querySelectorAll('[data-t]').forEach(el => {
    el.addEventListener('mousemove', e => { const r = ch.getBoundingClientRect(); tip.innerHTML = el.dataset.t; tip.style.display = 'block';
      tip.style.left = Math.min(e.clientX - r.left + 14, r.width - tip.offsetWidth - 8) + 'px'; tip.style.top = (e.clientY - r.top + 14) + 'px'; });
    el.addEventListener('mouseleave', () => tip.style.display = 'none');
  });
});
document.querySelectorAll('.chart[data-line]').forEach(ch => {
  const svg = ch.querySelector('svg'), tip = ch.querySelector('.tip'), cross = svg.querySelector('.cross');
  const series = JSON.parse(ch.dataset.line), x0 = +ch.dataset.x0, x1 = +ch.dataset.x1, tmax = +ch.dataset.tmax;
  svg.addEventListener('mousemove', e => {
    const b = svg.getBoundingClientRect(), vx = (e.clientX - b.left) / b.width * svg.viewBox.baseVal.width;
    if (vx < x0 || vx > x1) { tip.style.display = 'none'; cross.style.display = 'none'; return; }
    const t = (vx - x0) / (x1 - x0) * tmax; cross.setAttribute('x1', vx); cross.setAttribute('x2', vx); cross.style.display = 'block';
    let h = '<b>' + t.toFixed(1) + ' s</b>';
    series.forEach(s => { const i = Math.min(s.v.length - 1, Math.max(0, Math.round(t / s.step))); h += '<br><i class="swatch" style="background:' + s.c + '"></i> ' + s.n + ': ' + s.v[i].toFixed(1) + ' ms'; });
    tip.innerHTML = h; tip.style.display = 'block'; const r = ch.getBoundingClientRect();
    tip.style.left = Math.min(e.clientX - r.left + 14, r.width - tip.offsetWidth - 8) + 'px'; tip.style.top = (e.clientY - r.top + 14) + 'px';
  });
  svg.addEventListener('mouseleave', () => { tip.style.display = 'none'; cross.style.display = 'none'; });
});
</script></main></body></html>
""");
        return sb.ToString();
    }

    static string Legend(List<ModeResult> res) =>
        "<div class=\"legend\">" + string.Join("", res.Select(r => $"<span><i class=\"swatch\" style=\"background:{(r.Mode == "addon" ? "var(--series-addon)" : "var(--series-stock)")}\"></i>{Label(r.Mode)}</span>")) + "</div>";

    static string BarChart(List<ModeResult> res, List<PhaseInfo> phases, Func<Stats, double> get, string unit, string key)
    {
        const int W = 1060, Hh = 300, L = 44, R = 12, T = 18, B = 40;
        double max = res.SelectMany(r => r.Phases).Select(get).DefaultIfEmpty(1).Max();
        double step = NiceStep(max / 4);
        double top = Math.Max(step, Math.Ceiling(max / step) * step);
        var sb = new StringBuilder($"<div class=\"chart\" data-tip=\"{key}\">{Legend(res)}<svg viewBox=\"0 0 {W} {Hh}\" width=\"100%\" role=\"img\">");
        double ph = Hh - T - B, gw = (W - L - R) / (double)phases.Count;
        for (double v = 0; v <= top + 1e-9; v += step)
        {
            double y = T + ph - v / top * ph;
            sb.Append($"<line x1=\"{L}\" x2=\"{W - R}\" y1=\"{F(y)}\" y2=\"{F(y)}\" stroke=\"var(--line)\" stroke-width=\"1\"/>");
            sb.Append($"<text x=\"{L - 8}\" y=\"{F(y + 4)}\" text-anchor=\"end\">{F(v, "0")}</text>");
        }
        int n = res.Count;
        double bw = Math.Min(44, (gw - 28) / Math.Max(n, 1) - 2);
        for (int i = 0; i < phases.Count; i++)
        {
            double gx = L + i * gw + (gw - (bw * n + 2 * (n - 1))) / 2;
            for (int k = 0; k < n; k++)
            {
                var r = res[k];
                double v = i < r.Phases.Count ? get(r.Phases[i]) : 0;
                double h = v / top * ph, x = gx + k * (bw + 2), y = T + ph - h;
                string col = r.Mode == "addon" ? "var(--series-addon)" : "var(--series-stock)";
                string tip = $"<b>{H(phases[i].Label)}</b><br>{Label(r.Mode)}: {F(v)} {unit}";
                double rad = Math.Min(4, h / 2);
                sb.Append($"<path d=\"M{F(x)},{F(T + ph)} V{F(y + rad)} Q{F(x)},{F(y)} {F(x + rad)},{F(y)} H{F(x + bw - rad)} Q{F(x + bw)},{F(y)} {F(x + bw)},{F(y + rad)} V{F(T + ph)} Z\" fill=\"{col}\" data-t=\"{H(tip)}\"/>");
                sb.Append($"<text class=\"val\" x=\"{F(x + bw / 2)}\" y=\"{F(y - 5)}\" text-anchor=\"middle\">{F(v, "0")}</text>");
            }
            sb.Append($"<text x=\"{F(L + i * gw + gw / 2)}\" y=\"{Hh - 14}\" text-anchor=\"middle\">{H(phases[i].Label)}</text>");
        }
        sb.Append("</svg><div class=\"tip\"></div></div>");
        return sb.ToString();
    }

    static string LineChart(List<ModeResult> res, List<PhaseInfo> phases)
    {
        const int W = 1060, Hh = 320, L = 44, R = 12, T = 18, B = 40;
        const double Step = 0.5;   // seconds per point: the mean frame time in each half second
        double tmax = phases.Count > 0 ? phases[^1].Start + phases[^1].Len : 1;
        var series = new List<(ModeResult r, double[] v)>();
        foreach (var r in res)
        {
            // the scored pass closest to the mode's median average FPS
            var p = r.Scored.OrderBy(x => Math.Abs(Compute(x.Frames).AvgFps - r.All.AvgFps)).First();
            int nb = (int)Math.Ceiling(tmax / Step);
            var sum = new double[nb]; var cnt = new int[nb];
            foreach (var f in p.Frames) { int b = Math.Clamp((int)(f.T / Step), 0, nb - 1); sum[b] += f.Ms; cnt[b]++; }
            var v = new double[nb];
            for (int i = 0; i < nb; i++) v[i] = cnt[i] > 0 ? sum[i] / cnt[i] : (i > 0 ? v[i - 1] : 0);
            series.Add((r, v));
        }
        double max = series.SelectMany(s => s.v).DefaultIfEmpty(1).Max();
        double step = NiceStep(max / 4), top = Math.Max(step, Math.Ceiling(max / step) * step);
        double pw = W - L - R, ph = Hh - T - B;
        var js = "[" + string.Join(",", series.Select(s => $"{{\"n\":\"{Label(s.r.Mode)}\",\"c\":\"{(s.r.Mode == "addon" ? "#338ced" : "#e76624")}\",\"step\":{F(Step)},\"v\":[{string.Join(",", s.v.Select(x => F(x, "0.##")))}]}}")) + "]";
        var sb = new StringBuilder($"<div class=\"chart\" data-line='{H(js)}' data-x0=\"{L}\" data-x1=\"{W - R}\" data-tmax=\"{F(tmax)}\">{Legend(res)}<svg viewBox=\"0 0 {W} {Hh}\" width=\"100%\" role=\"img\">");
        for (double v = 0; v <= top + 1e-9; v += step)
        {
            double y = T + ph - v / top * ph;
            sb.Append($"<line x1=\"{L}\" x2=\"{W - R}\" y1=\"{F(y)}\" y2=\"{F(y)}\" stroke=\"var(--line)\" stroke-width=\"1\"/>");
            sb.Append($"<text x=\"{L - 8}\" y=\"{F(y + 4)}\" text-anchor=\"end\">{F(v, "0")}</text>");
        }
        sb.Append($"<text x=\"{L}\" y=\"{T - 6}\">ms per frame</text>");
        foreach (var p in phases)
        {
            double x = L + p.Start / tmax * pw;
            sb.Append($"<line x1=\"{F(x)}\" x2=\"{F(x)}\" y1=\"{T}\" y2=\"{T + ph}\" stroke=\"var(--line)\" stroke-dasharray=\"3 4\"/>");
            sb.Append($"<text x=\"{F(x + p.Len / tmax * pw / 2)}\" y=\"{Hh - 14}\" text-anchor=\"middle\">{H(p.Label)}</text>");
        }
        foreach (var (r, v) in series)
        {
            var pts = string.Join(" ", v.Select((y, i) => $"{F(L + (i + 0.5) * Step / tmax * pw)},{F(T + ph - Math.Min(y, top) / top * ph)}"));
            sb.Append($"<polyline points=\"{pts}\" fill=\"none\" stroke=\"{(r.Mode == "addon" ? "var(--series-addon)" : "var(--series-stock)")}\" stroke-width=\"2\" stroke-linejoin=\"round\"/>");
        }
        sb.Append($"<line class=\"cross\" y1=\"{T}\" y2=\"{T + ph}\" stroke=\"var(--text-secondary)\" stroke-width=\"1\" style=\"display:none\"/>");
        sb.Append("</svg><div class=\"tip\"></div></div>");
        return sb.ToString();
    }

    static double NiceStep(double raw)
    {
        if (raw <= 0) return 1;
        double mag = Math.Pow(10, Math.Floor(Math.Log10(raw))), n = raw / mag;
        return (n <= 1 ? 1 : n <= 2 ? 2 : n <= 5 ? 5 : 10) * mag;
    }
}
