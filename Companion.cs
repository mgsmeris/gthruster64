using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Windows.Forms;

namespace GThruster64;

/// <summary>
/// Follows the game's telemetry block for the overlay: keeps the recent frames, the shader
/// events and the live state, and runs F10 benchmarks of the running session.
/// </summary>
sealed class TelemetryMonitor : IDisposable
{
    public static volatile TelemetryMonitor Current;

    const int VK_F10 = 0x79;
    const int HistorySize = 16384;

    readonly int fixedPid;
    readonly bool hotkey;
    readonly Thread thread;
    volatile bool disposed;
    readonly object gate = new();

    TelemetryReader reader;
    readonly TmFrame[] ring = new TmFrame[HistorySize];
    long written;
    TmState state;

    public sealed record Recent(long At, uint Kind, string Name, float Ms);
    readonly List<Recent> recent = new();
    public long CompiledTotal, FromCacheTotal, PrefetchedTotal;

    BenchRecorder bench;
    public readonly Stopwatch BenchClock = new();
    public BenchResult LastResult;
    public string LastResultPath, LastError;
    public long LastResultAt;

    // the module's CPU sampler (profiler.h), run while a benchmark records
    ProfileReader profile;
    ProfileData profData;
    List<ModInfo> profModules;
    long modulesAt;
    /// <summary>The HTML report of the last recording: written in the background after the stop.</summary>
    public volatile string LastReportPath, LastReportError;
    public volatile bool WritingReport;
    public Task ReportTask = Task.CompletedTask;
    /// <summary>Whose modules name the samples; 0: the game's (tests use their own process).</summary>
    public int ModulesPid;

    public volatile string Status = "waiting for telemetry";
    /// <summary>Where F10 benchmarks are saved; null: Bench.CapturesDir().</summary>
    public string SaveDir;

    /// <param name="pid">The game; 0 follows Live.GamePid.</param>
    /// <param name="hotkey">F10 in game starts and stops a benchmark.</param>
    public TelemetryMonitor(int pid, bool hotkey)
    {
        fixedPid = pid; this.hotkey = hotkey;
        thread = new Thread(Run) { IsBackground = true, Name = "gthruster64-telemetry" };
        thread.Start();
        Current = this;
    }

    public bool Connected { get { lock (gate) return reader != null && state != null; } }
    public bool Benchmarking { get { lock (gate) return bench != null; } }
    public bool Profiling { get { lock (gate) return bench != null && profile != null; } }
    public double QpcFrequency { get { lock (gate) return state != null && state.QpcFrequency > 0 ? state.QpcFrequency : Stopwatch.Frequency; } }

    public TmState State { get { lock (gate) return state; } }

    /// <summary>Frames that ended within the last windowMs of frame time, oldest first.</summary>
    public List<TmFrame> Frames(double windowMs)
    {
        var list = new List<TmFrame>();
        lock (gate)
        {
            double acc = 0;
            for (long i = written - 1; i >= 0 && i >= written - HistorySize; i--)
            {
                var f = ring[i % HistorySize];
                list.Add(f);
                acc += f.FrameMs;
                if (acc >= windowMs) break;
            }
        }
        list.Reverse();
        return list;
    }

    /// <summary>Shader events from the last maxAgeMs, newest first.</summary>
    public List<Recent> RecentShaders(long maxAgeMs, int max)
    {
        long now = Environment.TickCount64;
        lock (gate) return recent.Where(r => now - r.At <= maxAgeMs).Reverse().Take(max).ToList();
    }

    void Run()
    {
        var frames = new List<TmFrame>();
        var events = new List<TmEvent>();
        long nextOpen = 0;
        bool f10Was = false;
        while (!disposed)
        {
            int pid = fixedPid > 0 ? fixedPid : Live.GamePid;
            if (reader != null && reader.Pid != pid) Close("game changed");
            if (reader == null && pid > 0 && Environment.TickCount64 >= nextOpen)
            {
                nextOpen = Environment.TickCount64 + 1000;
                var r = TelemetryReader.Open(pid, out var why);
                if (r != null)
                {
                    r.FromOldest();     // the frames still in the ring fill the graph at once
                    lock (gate) { reader = r; state = r.State(); }
                    Status = "telemetry";
                }
                else Status = why;
            }
            if (reader != null)
            {
                frames.Clear(); events.Clear();
                reader.ReadFrames(frames);
                reader.ReadEvents(events);
                var st = reader.State();
                long now = Environment.TickCount64;
                lock (gate)
                {
                    state = st;
                    foreach (var f in frames) ring[written++ % HistorySize] = f;
                    foreach (var e in events)
                    {
                        switch (e.Kind)
                        {
                            case Tm.EventShaderCompiled: CompiledTotal++; break;
                            case Tm.EventShaderFromCache: FromCacheTotal++; break;
                            case Tm.EventShaderPrefetched: PrefetchedTotal++; break;
                        }
                        if (e.Kind == Tm.EventShaderCompiled || e.Kind == Tm.EventHitch)
                        {
                            recent.Add(new Recent(now, e.Kind, e.NameText, e.Ms));
                            if (recent.Count > 32) recent.RemoveRange(0, recent.Count - 32);
                        }
                    }
                    if (bench != null) { bench.Frames.AddRange(frames); bench.Add(events); }
                    if (bench != null && profile != null)
                    {
                        profile.Poll(profData);
                        // the game's modules, to name the samples (refreshed: the game may be gone at the stop)
                        if (now - modulesAt > 5000) { modulesAt = now; var m = ProfileReport.Modules(ModulesPid > 0 ? ModulesPid : reader.Pid); if (m.Count > 0) profModules = m; }
                    }
                }
            }

            if (hotkey)
            {
                bool f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0 && GameInFront(pid);
                if (f10 && !f10Was) ToggleBenchmark();
                f10Was = f10;
            }
            Thread.Sleep(15);
        }
    }

    void Close(string why)
    {
        lock (gate)
        {
            profile?.Stop(); profile?.Dispose(); profile = null;
            reader?.Dispose(); reader = null; state = null;
            written = 0; recent.Clear(); CompiledTotal = FromCacheTotal = PrefetchedTotal = 0;
        }
        Status = why;
    }

    /// <summary>
    /// F10: starts a recording of the running session (frames, events and the module's CPU
    /// samples of the game and render threads), or stops it and saves NAME.bench.json,
    /// NAME.frames.csv and the report NAME.html (written in the background).
    /// </summary>
    public void ToggleBenchmark()
    {
        BenchRecorder done = null;
        ProfileData prof = null;
        List<ModInfo> mods = null;
        long lost = 0;
        double qpcFreq;
        TmState st;
        int pid;
        lock (gate)
        {
            if (reader == null) return;
            if (bench == null)
            {
                bench = new BenchRecorder(state, Bench.DefaultName(), reader.FramesLost);
                BenchClock.Restart();
                LastReportPath = null; LastReportError = null;
                string why = null;
                profile ??= ProfileReader.Open(reader.Pid, out why);
                if (profile != null)
                {
                    profData = new ProfileData();
                    profModules = ProfileReport.Modules(ModulesPid > 0 ? ModulesPid : reader.Pid); modulesAt = Environment.TickCount64;
                    profile.Start();
                }
                else Console.WriteLine($"profile: {why}; recording frames only");
                return;
            }
            done = bench; bench = null; lost = reader.FramesLost;
            BenchClock.Stop();
            if (profile != null) { profile.Poll(profData); profile.Stop(); prof = profData; profData = null; }
            var m = ProfileReport.Modules(ModulesPid > 0 ? ModulesPid : reader.Pid);
            mods = m.Count > 0 ? m : profModules;
            qpcFreq = state != null && state.QpcFrequency > 0 ? state.QpcFrequency : Stopwatch.Frequency;
            st = state; pid = reader.Pid;
        }
        BenchResult r;
        string path;
        try
        {
            (r, path) = done.Finish(SaveDir ?? Bench.CapturesDir(), lost);
            lock (gate) { LastResult = r; LastResultPath = path; LastError = null; LastResultAt = Environment.TickCount64; }
            Console.WriteLine($"Saved {path}");
        }
        catch (Exception ex)
        {
            lock (gate) { LastResult = null; LastError = ex.Message; LastResultAt = Environment.TickCount64; }
            return;
        }
        if (done.Frames.Count < 2) return;
        var html = Path.Combine(Path.GetDirectoryName(path)!, r.Name + ".html");
        WritingReport = true;
        ReportTask = Task.Run(() =>
        {
            try
            {
                ProfileReport.Write(html, r.Name, done.Frames, done.Events, prof, mods ?? new(), st, qpcFreq, r);
                LastReportPath = html;
                Console.WriteLine($"Report {html}");
            }
            catch (Exception ex) { LastReportError = ex.Message; Console.WriteLine($"report not written: {ex.Message}"); }
            finally { WritingReport = false; LastResultAt = Environment.TickCount64; }
        });
    }

    public void Dispose()
    {
        disposed = true;
        thread.Join(500);
        if (Benchmarking) ToggleBenchmark();       // a running benchmark is saved
        ReportTask.Wait(60000);        Close("closed");
        if (Current == this) Current = null;
    }

    public static bool GameInFront(int pid)
    {
        if (pid <= 0) return false;
        GetWindowThreadProcessId(GetForegroundWindow(), out var p);
        return p == pid;
    }

    [DllImport("user32.dll")] static extern short GetAsyncKeyState(int vKey);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
}

/// <summary>
/// gthruster64 companion --pid N: started by the launcher with every game start. Shows the
/// overlay from the module's telemetry (plus the ETW CPU breakdown only when already elevated;
/// it never asks for elevation), runs F10 benchmarks, and when the game exits writes the reports of
/// its recorded sessions and exits too.
/// </summary>
static class Companion
{
    public static int Run(int pid, bool overlay)
    {
        if (pid <= 0) { Console.Error.WriteLine("companion: --pid N is required"); return 1; }
        using var once = new Mutex(true, $"Local\\GThruster64Companion.{pid}", out bool first);
        if (!first) return 0;                     // one companion per game process
        Process game;
        try { game = Process.GetProcessById(pid); }
        catch { return 2; }
        var started = DateTime.UtcNow;
        if (overlay) RunOverlay(pid, game);
        else WaitForExit(pid, game);
        SessionReport.WriteNew(started);
        return 0;
    }

    static void WaitForExit(int pid, Process game)
    {
        try { game.WaitForExit(); }
        catch { while (Bench.ProcessAlive(pid)) Thread.Sleep(1000); }
    }

    static void RunOverlay(int pid, Process game)
    {
        Live.GamePid = pid;
        Live.Status = "";
        LiveMonitor etw = null;
        if (new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
        {
            etw = new LiveMonitor(pid);
            if (!etw.Start()) { etw.Dispose(); etw = null; }
        }
        using var monitor = new TelemetryMonitor(pid, hotkey: true);
        OverlayForm.Launch(out var form);
        WaitForExit(pid, game);
        form()?.CloseFromAnyThread();
        etw?.Dispose();
    }
}

/// <summary>
/// gthruster64 fake-telemetry: publishes synthetic telemetry under this process's id and shows
/// a stand-in game window, so companion --pid, the overlay and F10 benchmarks can be tried
/// without the game.
/// </summary>
static class FakeTelemetry
{
    public static int Run(int seconds)
    {
        int pid = Environment.ProcessId;
        using var w = new TelemetryWriter(pid, Tm.RendererD3D12, "0.0.0-fake", "fake-build", "gm_fake");
        Console.WriteLine($"Fake telemetry for pid {pid}: run  gthruster64 companion --pid {pid}  and focus the 'fake game' window.");
        var stop = new CancellationTokenSource();
        var writer = new Thread(() => Write(w, stop.Token)) { IsBackground = true };
        writer.Start();
        Application.EnableVisualStyles();
        using var form = new Form { Text = "gthruster64 fake game", Width = 1280, Height = 720, BackColor = System.Drawing.Color.FromArgb(40, 44, 52) };
        if (seconds > 0)
        {
            var t = new System.Windows.Forms.Timer { Interval = seconds * 1000 };
            t.Tick += (_, _) => form.Close();
            t.Start();
        }
        Application.Run(form);
        stop.Cancel();
        writer.Join();
        return 0;
    }

    static readonly string[] Shaders =
    {
        "vertexlit_and_unlit_generic_ps30", "lightmappedgeneric_ps30", "water_ps30", "skin_ps30",
        "vertexlit_and_unlit_generic_vs30", "worldtwotextureblend_ps30", "refract_ps30", "spritecard_ps30",
    };

    /// <summary>About 144 fps with noise, a shader burst every few seconds and an occasional hitch.</summary>
    static void Write(TelemetryWriter w, CancellationToken stop)
    {
        var rnd = new Random(1);
        int frame = 0, compiling = 0, queued = 0, shadersTotal = 1200, pipelines = 300;
        var clock = Stopwatch.StartNew();
        double next = 0;
        while (!stop.IsCancellationRequested)
        {
            bool burst = frame % 700 < 40;
            bool hitch = frame % 1500 == 1499;
            var f = new TmFrame
            {
                GameMs = 3.5f + (float)rnd.NextDouble(),
                RenderWaitMs = 0.6f + (float)rnd.NextDouble() * 0.6f,
                DrawMs = 2.6f + (float)rnd.NextDouble(),
                PresentMs = 0.4f,
                GpuWaitMs = 1.2f + (float)rnd.NextDouble(),
                Draws = (uint)(2800 + rnd.Next(400)),
                ConstantKB = (uint)(900 + rnd.Next(100)),
            };
            f.RecordMs = f.DrawMs * 0.45f;
            if (burst)
            {
                f.ShadersCompiled = (uint)rnd.Next(0, 3);
                f.ShaderMs = f.ShadersCompiled * 0.8f;
                f.WaitingShaders = (uint)rnd.Next(0, 12);
                f.PipelinesMade = f.ShadersCompiled;
                f.PipelineMs = f.PipelinesMade * 0.3f;
                compiling = rnd.Next(1, 4); queued = rnd.Next(0, 20);
            }
            else { compiling = 0; queued = 0; }
            f.ShadersFromCache = (uint)(rnd.Next(100) < 3 ? 1 : 0);
            f.FrameMs = 6.9f + (float)(rnd.NextDouble() * 0.4 - 0.2) + f.ShaderMs + (hitch ? 45 : 0);
            f.QpcEnd = Stopwatch.GetTimestamp();
            w.WriteFrame(f);
            for (int i = 0; i < f.ShadersCompiled; i++)
            {
                var name = Shaders[rnd.Next(Shaders.Length)];
                w.WriteEvent(Tm.EventShaderCompiled, 5 + (float)rnd.NextDouble() * 20, rnd.Next(64), rnd.Next(8), name);
                w.WriteEvent(Tm.EventPipelineMade, 0.3f, 0, 0, "");
                shadersTotal++; pipelines++;
            }
            if (f.ShadersFromCache > 0) w.WriteEvent(Tm.EventShaderFromCache, 0.1f, 0, 0, Shaders[rnd.Next(Shaders.Length)]);
            if (hitch) w.WriteEvent(Tm.EventHitch, f.FrameMs, 0, 0, "shader compile");
            w.SetLive(compiling, queued, shadersTotal, pipelines, compiling > 0 ? Shaders[frame / 7 % Shaders.Length] : "");
            frame++;
            next += f.FrameMs;
            double wait = next - clock.Elapsed.TotalMilliseconds;
            if (wait > 1) Thread.Sleep((int)wait);
        }
    }
}
