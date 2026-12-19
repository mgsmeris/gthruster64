using System.Diagnostics;
using Microsoft.Diagnostics.Tracing;
using Microsoft.Diagnostics.Tracing.Parsers.Kernel;

namespace GThruster64;

/// <summary>
/// One sequential pass over the raw .etl (no .etlx conversion). Stack-walk events are
/// matched to the event they belong to by (thread, QPC timestamp); kernel and deferred
/// user-mode parts are joined, and compressed stack keys are resolved when their
/// definitions arrive.
/// </summary>
static class TraceReader
{
    const ulong KernelBase = 0xFFFF800000000000UL;

    sealed class Pending
    {
        public readonly List<ulong> Frames = new(48);
        public int OpenKeys;           // key references not yet resolved
        public List<(int at, ulong[] frames)> Resolved; // key definitions, inserted at position
        public bool HasUser;
        public double Created;
        public int Id;
    }

    public static Capture Read(string etlPath, string processName)
    {
        var sw = Stopwatch.StartNew();
        var gamePids = new HashSet<int>();
        var procNames = new Dictionary<int, string>();
        bool IsGame(string image)
        {
            var n = Path.GetFileNameWithoutExtension(image ?? "");
            return n.Equals(processName, StringComparison.OrdinalIgnoreCase) ||
                   n.Equals(processName + "_win64", StringComparison.OrdinalIgnoreCase);
        }

        // raw records, tagged with pid; stacks hold pending ids until the end
        var samples = new List<(int pid, Sample s)>();
        var switches = new List<(int newPid, int oldPid, Switch s)>();
        var readies = new List<(int pid, Ready r)>();
        var files = new List<(int pid, FileOp f)>();
        var presents = new List<(int pid, Present p)>();
        var markers = new List<double>();
        var diag = new Dictionary<string, int>();
        var mods = new Dictionary<int, List<ModInfo>>();
        var kernelMods = new List<ModInfo>();
        double sessionStart = double.NaN, sessionStop = double.NaN;
        var markerGuid = Providers.MarkerGuid;
        var luaStacks = new List<string>();
        var luaIndex = new Dictionary<string, int>();
        var luaSamples = new List<(int pid, LuaSample s)>();
        var gcEvents = new List<(int pid, GcEvent g)>();

        // stack plumbing
        var pending = new Dictionary<(int tid, long qpc), Pending>();
        var pendingToStack = new List<int>();
        var waitingKeys = new Dictionary<ulong, List<(Pending p, int at)>>();
        var intern = new Dictionary<ulong[], int>(new StackComparer());
        var stacks = new List<ulong[]>();
        long events = 0;

        int NewPending(int tid, long qpc, double t)
        {
            var p = new Pending { Id = pendingToStack.Count, Created = t };
            pendingToStack.Add(-1);
            pending[(tid, qpc)] = p; // a later event with the same key replaces an orphan
            return p.Id;
        }

        void Finish(Pending p)
        {
            ulong[] arr;
            if (p.Resolved == null) arr = p.Frames.ToArray();
            else
            {
                var l = new List<ulong>(p.Frames.Count + 64);
                int fi = 0;
                foreach (var (at, fr) in p.Resolved.OrderBy(x => x.at))
                {
                    while (fi < at && fi < p.Frames.Count) l.Add(p.Frames[fi++]);
                    l.AddRange(fr);
                }
                while (fi < p.Frames.Count) l.Add(p.Frames[fi++]);
                arr = l.ToArray();
            }
            if (!intern.TryGetValue(arr, out var id)) { id = stacks.Count; stacks.Add(arr); intern[arr] = id; }
            pendingToStack[p.Id] = id;
        }

        void Prune(double now)
        {
            var old = pending.Where(kv => now - kv.Value.Created > 250 && kv.Value.OpenKeys == 0).ToList();
            foreach (var kv in old) { pending.Remove(kv.Key); Finish(kv.Value); }
        }

        using var src = new ETWTraceEventSource(etlPath);
        var k = src.Kernel;

        k.ProcessDCStart += d => { procNames[d.ProcessID] = d.ImageFileName; if (IsGame(d.ImageFileName)) gamePids.Add(d.ProcessID); };
        k.ProcessStart += d => { procNames[d.ProcessID] = d.ImageFileName; if (IsGame(d.ImageFileName)) gamePids.Add(d.ProcessID); };

        void OnImage(ImageLoadTraceData d)
        {
            var m = new ModInfo(d.ImageBase, d.ImageBase + (ulong)d.ImageSize, d.FileName);
            if (d.ImageBase >= KernelBase) { kernelMods.Add(m); return; }
            if (!gamePids.Contains(d.ProcessID)) return;
            if (!mods.TryGetValue(d.ProcessID, out var l)) mods[d.ProcessID] = l = new List<ModInfo>();
            l.Add(m);
        }
        k.ImageDCStart += OnImage;
        k.ImageLoad += OnImage;

        k.PerfInfoSample += d =>
        {
            if (!gamePids.Contains(d.ProcessID)) return;
            int id = NewPending(d.ThreadID, d.TimeStampQPC, d.TimeStampRelativeMSec);
            samples.Add((d.ProcessID, new Sample(d.TimeStampRelativeMSec, d.ThreadID, id)));
        };
        k.ThreadCSwitch += d =>
        {
            bool inGame = gamePids.Contains(d.NewProcessID), outGame = gamePids.Contains(d.OldProcessID);
            if (!inGame && !outGame) return;
            int inId = inGame ? NewPending(d.NewThreadID, d.TimeStampQPC, d.TimeStampRelativeMSec) : -1;
            int outId = outGame ? NewPending(d.OldThreadID, d.TimeStampQPC, d.TimeStampRelativeMSec) : -1;
            switches.Add((d.NewProcessID, d.OldProcessID, new Switch(d.TimeStampRelativeMSec, d.NewThreadID, d.OldThreadID,
                (int)d.OldThreadWaitReason, (int)d.OldThreadState, inId, outId)));
        };
        k.DispatcherReadyThread += d =>
        {
            if (!gamePids.Contains(d.AwakenedProcessID)) return;
            int id = NewPending(d.ThreadID, d.TimeStampQPC, d.TimeStampRelativeMSec);
            readies.Add((d.AwakenedProcessID, new Ready(d.TimeStampRelativeMSec, d.AwakenedThreadID, d.ThreadID, d.ProcessID, id)));
        };
        k.FileIORead += d =>
        {
            if (gamePids.Contains(d.ProcessID)) files.Add((d.ProcessID, new FileOp(d.TimeStampRelativeMSec, d.ThreadID, d.FileName, d.IoSize, false, 0)));
        };
        k.FileIOCreate += d =>
        {
            if (gamePids.Contains(d.ProcessID)) files.Add((d.ProcessID, new FileOp(d.TimeStampRelativeMSec, d.ThreadID, d.FileName, 0, false, 0)));
        };
        k.DiskIORead += d =>
        {
            if (gamePids.Contains(d.ProcessID)) files.Add((d.ProcessID, new FileOp(d.TimeStampRelativeMSec, d.ThreadID, d.FileName, d.TransferSize, true, d.ElapsedTimeMSec)));
        };

        k.StackWalkStack += d =>
        {
            if (!pending.TryGetValue((d.ThreadID, d.EventTimeStampQPC), out var p)) return;
            bool user = false;
            for (int i = 0; i < d.FrameCount; i++)
            {
                ulong ip = d.InstructionPointer(i);
                p.Frames.Add(ip);
                if (ip < KernelBase) user = true;
            }
            if (user) p.HasUser = true;
            if (p.HasUser && p.OpenKeys == 0) { pending.Remove((d.ThreadID, d.EventTimeStampQPC)); Finish(p); }
        };
        void OnKeyRef(StackWalkRefTraceData d, bool userPart)
        {
            if (!pending.TryGetValue((d.ThreadID, d.EventTimeStampQPC), out var p)) return;
            p.OpenKeys++;
            if (userPart) p.HasUser = true;
            if (!waitingKeys.TryGetValue(d.StackKey, out var l)) waitingKeys[d.StackKey] = l = new();
            l.Add((p, p.Frames.Count));
        }
        k.StackWalkStackKeyKernel += d => OnKeyRef(d, false);
        k.StackWalkStackKeyUser += d => OnKeyRef(d, true);
        void OnKeyDef(StackWalkDefTraceData d)
        {
            if (!waitingKeys.Remove(d.StackKey, out var l)) return;
            var frames = new ulong[d.FrameCount];
            for (int i = 0; i < frames.Length; i++) frames[i] = d.InstructionPointer(i);
            foreach (var (p, at) in l)
            {
                (p.Resolved ??= new()).Add((at, frames));
                p.OpenKeys--;
            }
        }
        k.StackWalkKeyDelete += OnKeyDef;
        k.StackWalkKeyRundown += OnKeyDef;

        src.UnhandledEvents += e =>
        {
            var g = e.ProviderGuid;
            if (g == markerGuid)
            {
                if ((int)e.ID == Markers.StutterId) markers.Add(e.TimeStampRelativeMSec);
                else if ((int)e.ID == Markers.StartId) sessionStart = e.TimeStampRelativeMSec;
                else if ((int)e.ID == Markers.StopId) sessionStop = e.TimeStampRelativeMSec;
                return;
            }
            if (!gamePids.Contains(e.ProcessID)) return;
            if (g == Providers.InGame)
            {
                int op = (int)e.Opcode;
                var dk = $"InGame op={op}";
                diag[dk] = diag.GetValueOrDefault(dk) + 1;
                if (op == 13)
                {
                    // TraceLogging payload: float ms, uint64 heap, uint32 strings, char phase[] (nul-terminated)
                    var gd = e.EventData();
                    if (gd.Length < 17) return;
                    int end = Array.IndexOf(gd, (byte)0, 16); if (end < 0) end = gd.Length;
                    gcEvents.Add((e.ProcessID, new GcEvent(e.TimeStampRelativeMSec, BitConverter.ToSingle(gd, 0),
                        BitConverter.ToInt64(gd, 4), BitConverter.ToInt32(gd, 12), System.Text.Encoding.ASCII.GetString(gd, 16, end - 16))));
                    return;
                }
                if (op != 10) return;
                // TraceLogging payload: uint8 vm, int32 samples, uint16 len, len bytes (stack text)
                var d = e.EventData();
                if (d.Length < 7) return;
                int len = Math.Min(BitConverter.ToUInt16(d, 5), d.Length - 7);
                var text = System.Text.Encoding.UTF8.GetString(d, 7, len);
                if (!luaIndex.TryGetValue(text, out var si)) { si = luaStacks.Count; luaStacks.Add(text); luaIndex[text] = si; }
                luaSamples.Add((e.ProcessID, new LuaSample(e.TimeStampRelativeMSec, d[0], BitConverter.ToInt32(d, 1), si)));
                return;
            }
            string source = g == Providers.D3D9 ? "D3D9" : g == Providers.Dxgi ? "DXGI" : g == Providers.DxgKrnl ? "DxgKrnl" : null;
            if (source == null) return;
            var key = $"{source} id={(int)e.ID} op={(int)e.Opcode}";
            diag[key] = diag.GetValueOrDefault(key) + 1;
            // D3D9: event 1 = task Present, opcode Start (checked against the provider manifest)
            if (source == "D3D9" && (int)e.ID == 1) presents.Add((e.ProcessID, new Present(e.TimeStampRelativeMSec, e.ThreadID, "D3D9")));
            else if (source == "DXGI" && (int)e.ID == 42) presents.Add((e.ProcessID, new Present(e.TimeStampRelativeMSec, e.ThreadID, "DXGI")));
        };

        src.AllEvents += e =>
        {
            if ((++events & 0x3FFFF) == 0)
            {
                Prune(e.TimeStampRelativeMSec);
                Console.Write($"\r  {events / 1_000_000.0:0.0}M events, {e.TimeStampRelativeMSec / 1000:0}s into the trace   ");
            }
        };

        Console.WriteLine("Reading the trace (one pass) ...");
        src.Process();
        Console.WriteLine();
        foreach (var p in pending.Values) Finish(p);
        pending.Clear();

        if (gamePids.Count == 0 || samples.Count == 0)
            throw new Exception($"No '{processName}' process with samples in the trace. Processes seen: " +
                string.Join(", ", procNames.Values.Distinct().Take(20)));

        int pid = samples.GroupBy(s => s.pid).OrderByDescending(g => g.Count()).First().Key;
        int S(int pendingId) => pendingId < 0 ? -1 : pendingToStack[pendingId];

        var cap = new Capture
        {
            ProcessName = procNames.GetValueOrDefault(pid, processName),
            Pid = pid,
            SessionStart = sessionStart,
            SessionStop = sessionStop,
            Markers = markers,
            Stacks = stacks,
            KernelModules = kernelMods,
            Modules = mods.GetValueOrDefault(pid) ?? new(),
            ProcessNames = procNames,
            Diag = diag,
        };
        cap.Samples = samples.Where(x => x.pid == pid).Select(x => x.s with { Stack = S(x.s.Stack) }).ToList();
        cap.Switches = switches.Where(x => x.newPid == pid || x.oldPid == pid)
            .Select(x => x.s with
            {
                InStack = x.newPid == pid ? S(x.s.InStack) : -1,
                OutStack = x.oldPid == pid ? S(x.s.OutStack) : -1,
                NewTid = x.newPid == pid ? x.s.NewTid : -1,
                OldTid = x.oldPid == pid ? x.s.OldTid : -1,
            }).ToList();
        cap.Readies = readies.Where(x => x.pid == pid).Select(x => x.r with { Stack = S(x.r.Stack) }).ToList();
        cap.Files = files.Where(x => x.pid == pid).Select(x => x.f).ToList();
        cap.Presents = presents.Where(x => x.pid == pid).Select(x => x.p).ToList();
        cap.IntervalMs = EstimateInterval(cap.Samples);
        cap.LuaStacks = luaStacks;
        cap.LuaSamples = luaSamples.Where(x => x.pid == pid).Select(x => x.s).ToList();
        cap.GcEvents = gcEvents.Where(x => x.pid == pid).Select(x => x.g).ToList();

        Console.WriteLine($"  read {events / 1_000_000.0:0.0}M events in {sw.Elapsed.TotalSeconds:0}s; {stacks.Count:N0} unique stacks");
        return cap;
    }

    /// <summary>Sampling interval from the busiest thread: consecutive samples while it runs.</summary>
    static double EstimateInterval(List<Sample> samples)
    {
        var busiest = samples.GroupBy(s => s.Tid).OrderByDescending(g => g.Count()).First().Select(s => s.T).OrderBy(t => t).ToArray();
        var gaps = new List<double>();
        for (int i = 1; i < busiest.Length; i++) { var g = busiest[i] - busiest[i - 1]; if (g > 0.05 && g < 20) gaps.Add(g); }
        if (gaps.Count == 0) return 1;
        gaps.Sort();
        return Math.Round(gaps[gaps.Count / 2], 3);
    }

    sealed class StackComparer : IEqualityComparer<ulong[]>
    {
        public bool Equals(ulong[] a, ulong[] b) => a.AsSpan().SequenceEqual(b);
        public int GetHashCode(ulong[] a)
        {
            var h = new HashCode();
            foreach (var x in a) h.Add(x);
            return h.ToHashCode();
        }
    }
}
