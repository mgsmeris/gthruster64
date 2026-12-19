using System.Diagnostics;
using Microsoft.Diagnostics.Tracing;
using Microsoft.Diagnostics.Tracing.Parsers;
using Microsoft.Diagnostics.Tracing.Parsers.Kernel;
using Microsoft.Diagnostics.Tracing.Session;

namespace GThruster64;

/// <summary>One finished frame for the overlay. G holds ms per display group.</summary>
sealed class LiveFrame
{
    public double T, Dur;
    public readonly float[] G = new float[Live.Groups];
}

/// <summary>State shared between the recorder, the ETW monitor and the overlay.</summary>
static class Live
{
    public const int Groups = 8;
    public static readonly string[] GroupNames =
    {
        "Lua", "Game+engine", "Render", "Driver", "GPU wait", "Sleep", "Other wait", "System",
    };
    public const int GLua = 0, GGame = 1, GRender = 2, GDriver = 3, GWaitGpu = 4, GSleep = 5, GWaitOther = 6, GSystem = 7;

    public static int GroupOfCat(int cat) => cat switch
    {
        Cat.Lua or Cat.LuaJit => GLua,
        Cat.Render => GRender,
        Cat.Driver => GDriver,
        Cat.Kernel or Cat.System or Cat.Unsampled => GSystem,
        _ => GGame,
    };

    const int RingSize = 8192;
    static readonly LiveFrame[] ring = new LiveFrame[RingSize];
    static long written;
    static readonly object gate = new();

    public static void Push(LiveFrame f)
    {
        lock (gate) { ring[written % RingSize] = f; written++; }
    }

    /// <summary>Frames that ended within the last windowMs, oldest first.</summary>
    public static List<LiveFrame> Recent(double windowMs)
    {
        var list = new List<LiveFrame>();
        lock (gate)
        {
            if (written == 0) return list;
            var last = ring[(written - 1) % RingSize];
            for (long i = written - 1; i >= 0 && i >= written - RingSize; i--)
            {
                var f = ring[i % RingSize];
                if (last.T + last.Dur - (f.T + f.Dur) > windowMs) break;
                list.Add(f);
            }
        }
        list.Reverse();
        return list;
    }

    // recorder state
    public static volatile string Status = "starting";
    public static volatile bool Recording;
    public static readonly Stopwatch RecordClock = new();
    public static volatile int Markers;
    public static volatile bool KernelOk;
    public static volatile int GamePid = -1;
    public static volatile bool FrameEventsSeen;
}

/// <summary>
/// Real-time ETW session that turns D3D9 Present events plus CPU samples and context
/// switches of the game's main thread into per-frame group timings for the overlay.
/// Runs alongside the WPR recording; never opens a handle to the game.
/// </summary>
sealed class LiveMonitor : IDisposable
{
    const string SessionName = "gthruster64-live";
    TraceEventSession session;
    Thread worker, pidWatcher;
    volatile bool disposed;
    readonly int fixedPid;

    /// <param name="gamePid">The game process; 0 finds Garry's Mod by name.</param>
    public LiveMonitor(int gamePid = 0) { fixedPid = gamePid; }

    // module maps for every process, so a game restart is handled
    sealed class Mod { public ulong Base, End; public int Cat; public bool PresentPath; }
    readonly Dictionary<int, List<Mod>> modules = new();

    int pid = -1, mainTid = -1;
    readonly Dictionary<int, int> presentsByTid = new();
    int presentsSinceElect;

    double lastPresent = -1;
    readonly int[] cpuCounts = new int[Live.Groups];
    readonly double[] offMs = new double[Live.Groups];
    double offStart = -1; int offReason, offState;

    // waiting for the stack that follows a sample / switch-in of the main thread
    double pendingSampleT = -1; ulong pendingSampleIp;
    double pendingSwitchT = -1, pendingSwitchMs;

    public bool Start()
    {
        try
        {
            session = new TraceEventSession(SessionName) { StopOnDispose = true };
            try
            {
                session.EnableKernelProvider(
                    KernelTraceEventParser.Keywords.Profile | KernelTraceEventParser.Keywords.ContextSwitch |
                    KernelTraceEventParser.Keywords.ImageLoad | KernelTraceEventParser.Keywords.Process |
                    KernelTraceEventParser.Keywords.Thread,
                    KernelTraceEventParser.Keywords.Profile | KernelTraceEventParser.Keywords.ContextSwitch);
                Live.KernelOk = true;
            }
            catch (Exception ex)
            {
                // Without a private kernel logger the overlay still shows frame times.
                Console.WriteLine($"overlay: CPU breakdown unavailable ({ex.Message}); showing frame times only.");
                session.Dispose();
                session = new TraceEventSession(SessionName) { StopOnDispose = true };
                Live.KernelOk = false;
            }
            session.EnableProvider(Providers.D3D9, TraceEventLevel.Verbose, ulong.MaxValue);
        }
        catch (Exception ex)
        {
            Console.WriteLine($"overlay: live session failed: {ex.Message}");
            return false;
        }

        var src = session.Source;
        if (Live.KernelOk)
        {
            src.Kernel.ImageLoad += OnImage;
            src.Kernel.ImageDCStart += OnImage;
            src.Kernel.PerfInfoSample += OnSample;
            src.Kernel.ThreadCSwitch += OnSwitch;
            src.Kernel.StackWalkStack += OnStack;
        }
        src.AllEvents += OnAny;

        worker = new Thread(() => { try { src.Process(); } catch { } }) { IsBackground = true, Name = "gthruster64-live" };
        worker.Start();
        if (fixedPid > 0) Live.GamePid = fixedPid;
        else
        {
            pidWatcher = new Thread(WatchPid) { IsBackground = true };
            pidWatcher.Start();
        }
        return true;
    }

    void WatchPid()
    {
        while (!disposed)
        {
            var p = Process.GetProcessesByName("gmod").Concat(Process.GetProcessesByName("gmod_win64")).FirstOrDefault();
            Live.GamePid = p?.Id ?? -1;
            Thread.Sleep(1000);
        }
    }

    void OnImage(ImageLoadTraceData d)
    {
        var path = d.FileName ?? "";
        var name = Path.GetFileNameWithoutExtension(path).ToLowerInvariant();
        var m = new Mod
        {
            Base = d.ImageBase, End = d.ImageBase + (ulong)d.ImageSize, Cat = Cat.ForModule(name, path),
            PresentPath = name is "d3d9" or "dxgi" or "shaderapidx9" or "d3d9on12" || Cat.IsDriver(name),
        };
        lock (modules)
        {
            if (!modules.TryGetValue(d.ProcessID, out var list)) modules[d.ProcessID] = list = new List<Mod>();
            list.Add(m);
            list.Sort((a, b) => a.Base.CompareTo(b.Base));
        }
    }

    Mod Find(ulong addr)
    {
        lock (modules)
        {
            if (!modules.TryGetValue(pid, out var list)) return null;
            int lo = 0, hi = list.Count - 1;
            while (lo <= hi)
            {
                int mid = (lo + hi) >> 1;
                if (addr < list[mid].Base) hi = mid - 1;
                else if (addr >= list[mid].End) lo = mid + 1;
                else return list[mid];
            }
        }
        return null;
    }

    int CatOf(ulong addr)
    {
        if (addr >= 0xFFFF800000000000UL) return Cat.Kernel;
        return Find(addr)?.Cat ?? Cat.LuaJit; // unmapped user code in the game is LuaJIT output
    }

    bool SyncPid()
    {
        int p = Live.GamePid;
        if (p != pid) { pid = p; mainTid = -1; presentsByTid.Clear(); lastPresent = -1; ResetFrame(); }
        return pid > 0;
    }

    void OnAny(TraceEvent e)
    {
        if (e.ProviderGuid != Providers.D3D9 || (int)e.ID != 1) return; // Present/Start
        if (!SyncPid() || e.ProcessID != pid) return;
        Live.FrameEventsSeen = true;
        int tid = e.ThreadID;
        presentsByTid[tid] = presentsByTid.GetValueOrDefault(tid) + 1;
        if (++presentsSinceElect >= 120)
        {
            presentsSinceElect = 0;
            int best = presentsByTid.OrderByDescending(kv => kv.Value).First().Key;
            if (best != mainTid) { mainTid = best; lastPresent = -1; ResetFrame(); }
            presentsByTid.Clear();
        }
        if (mainTid < 0) mainTid = tid;
        if (tid != mainTid) return;

        double t = e.TimeStampRelativeMSec;
        if (lastPresent >= 0)
        {
            double dur = t - lastPresent;
            if (dur > 0 && dur < 5000)
            {
                var f = new LiveFrame { T = lastPresent, Dur = dur };
                double off = Math.Min(dur, offMs.Sum());
                double on = dur - off;
                for (int g = 0; g < Live.Groups; g++) f.G[g] = (float)(offMs[g] * (off / Math.Max(1e-9, offMs.Sum())));
                int n = cpuCounts.Sum();
                if (!Live.KernelOk) { /* frame time only */ }
                else if (n == 0) f.G[Live.GSystem] += (float)on;
                else for (int g = 0; g < Live.Groups; g++) f.G[g] += (float)(on * cpuCounts[g] / n);
                Live.Push(f);
            }
        }
        lastPresent = t;
        ResetFrame();
    }

    void ResetFrame()
    {
        Array.Clear(cpuCounts);
        Array.Clear(offMs);
    }

    void OnSample(SampledProfileTraceData d)
    {
        if (d.ProcessID != pid || d.ThreadID != mainTid || lastPresent < 0) return;
        FlushPendingSample();
        pendingSampleT = d.TimeStampRelativeMSec;
        pendingSampleIp = d.InstructionPointer;
    }

    void FlushPendingSample()
    {
        if (pendingSampleT < 0) return;
        cpuCounts[Live.GroupOfCat(CatOf(pendingSampleIp))]++; // no stack arrived: leaf module
        pendingSampleT = -1;
    }

    void OnSwitch(CSwitchTraceData d)
    {
        if (mainTid < 0) return;
        double t = d.TimeStampRelativeMSec;
        if (d.OldThreadID == mainTid)
        {
            offStart = t; offReason = (int)d.OldThreadWaitReason; offState = (int)d.OldThreadState;
        }
        if (d.NewThreadID == mainTid && offStart >= 0)
        {
            double a = lastPresent >= 0 ? Math.Max(offStart, lastPresent) : offStart;
            double ms = Math.Max(0, t - a);
            offStart = -1;
            if (ms <= 0) return;
            const int Ready = 1, DeferredReady = 7, DelayExecution = 4, WrPreempted = 32, WrDispatchInt = 31;
            if (offState == Ready || offState == DeferredReady || offReason == WrPreempted || offReason == WrDispatchInt)
                offMs[Live.GWaitOther] += ms;
            else if (offReason == DelayExecution)
                offMs[Live.GSleep] += ms;
            else
            {
                if (pendingSwitchT >= 0) offMs[Live.GWaitOther] += pendingSwitchMs;
                pendingSwitchT = t; pendingSwitchMs = ms; // classified when its stack arrives
            }
        }
    }

    void OnStack(StackWalkStackTraceData d)
    {
        if (d.ThreadID != mainTid || d.ProcessID != pid) return;
        double t = d.EventTimeStampRelativeMSec;
        if (pendingSampleT >= 0 && Math.Abs(t - pendingSampleT) < 0.0005)
        {
            int owner = -1, leaf = -1;
            for (int i = 0; i < d.FrameCount; i++)
            {
                int c = CatOf(d.InstructionPointer(i));
                if (leaf < 0) leaf = c;
                if (!Cat.Passthrough(c)) { owner = c; break; }
            }
            cpuCounts[Live.GroupOfCat(owner >= 0 ? owner : leaf)]++;
            pendingSampleT = -1;
        }
        else if (pendingSwitchT >= 0 && Math.Abs(t - pendingSwitchT) < 0.0005)
        {
            bool gpu = false;
            for (int i = 0; i < d.FrameCount && !gpu; i++)
            {
                ulong ip = d.InstructionPointer(i);
                if (ip < 0xFFFF800000000000UL && Find(ip)?.PresentPath == true) gpu = true;
            }
            offMs[gpu ? Live.GWaitGpu : Live.GWaitOther] += pendingSwitchMs;
            pendingSwitchT = -1;
        }
    }

    public void Dispose()
    {
        disposed = true;
        try { session?.Dispose(); } catch { }
    }
}
