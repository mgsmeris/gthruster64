using System.Diagnostics;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Text;

namespace GThruster64;

// Mirror of native\telemetry.h: the shared memory the in-game module publishes. Change both
// together; the sizes and offsets are checked by selftest-telemetry.
static class Tm
{
    public const uint Magic = 0x34365447;      // "GT64"
    public const uint Version = 2;
    public const int FrameCapacity = 8192;
    public const int EventCapacity = 2048;

    public const uint RendererD3D9 = 0, RendererD3D12 = 1;
    public const uint FlagSafeMode = 1, FlagRenderThread = 2, FlagLuaVm = 4;

    public const uint EventShaderCompiled = 1, EventShaderFromCache = 2, EventShaderPrefetched = 3,
        EventPipelineMade = 4, EventHitch = 5, EventMarker = 6;

    public static unsafe readonly int HeaderSize = sizeof(TmHeader);
    public static unsafe readonly int FramesOffset = sizeof(TmHeader);
    public static unsafe readonly int EventsOffset = FramesOffset + FrameCapacity * sizeof(TmFrame);
    public static unsafe readonly int BlockSize = EventsOffset + EventCapacity * sizeof(TmEvent);

    public static string BlockName(int pid) => $"Local\\GThruster64Telemetry.{pid}";

    public static string RendererName(uint r) => r == RendererD3D12 ? "D3D12" : r == RendererD3D9 ? "D3D9" : $"renderer {r}";

    /// <summary>A zero-terminated char array; stops at the first zero, control characters dropped.</summary>
    public static unsafe string Str(byte* p, int n)
    {
        int len = 0;
        while (len < n && p[len] != 0) len++;
        var s = Encoding.UTF8.GetString(p, len);
        return s.Any(char.IsControl) ? new string(s.Where(c => !char.IsControl(c)).ToArray()) : s;
    }

    public static unsafe void SetStr(byte* p, int n, string s)
    {
        var b = Encoding.UTF8.GetBytes(s ?? "");
        int len = Math.Min(b.Length, n - 1);
        for (int i = 0; i < n; i++) p[i] = i < len ? b[i] : (byte)0;
    }
}

/// <summary>telemetry::Frame. Times in milliseconds.</summary>
[StructLayout(LayoutKind.Sequential, Pack = 8)]
struct TmFrame
{
    public long Seq;
    public long QpcEnd;
    public float FrameMs, GameMs, RenderWaitMs, DrawMs, RecordMs, PresentMs, GpuWaitMs, ShaderMs, PipelineMs;
    public uint Draws, Skipped, WaitingShaders, ShadersCompiled, ShadersFromCache, PipelinesMade, ConstantKB;
    public float GcMs;   // Lua collector time in the frame (the native field was padding before 0.2.24: 0 from older modules)
    public float GpuMs;  // GPU busy time of the latest finished frame, D3D12 (padding before 0.2.80: 0 from older modules)
    public float RenderBusyMs;   // our material system: the render thread's busy time since the last frame
    public uint Generated;       // pictures generated since the last frame (the native field was padding before: 0 from older modules)
}

/// <summary>telemetry::Event.</summary>
[StructLayout(LayoutKind.Sequential, Pack = 8)]
unsafe struct TmEvent
{
    public long Seq;
    public long Qpc;
    public uint Kind;
    public float Ms;
    public int A, B;
    public fixed byte Name[96];

    public string NameText
    {
        get { fixed (byte* p = Name) return Tm.Str(p, 96); }
        set { fixed (byte* p = Name) Tm.SetStr(p, 96, value); }
    }
}

/// <summary>telemetry::Header.</summary>
[StructLayout(LayoutKind.Sequential, Pack = 8)]
unsafe struct TmHeader
{
    public uint Magic, Version, FrameCapacity, EventCapacity;
    public long QpcFrequency;
    public uint Renderer, Flags, ProcessId, Pad0;
    public fixed byte ModuleVersion[16];
    public fixed byte GameBuild[32];
    public fixed byte Map[64];
    public long FrameCount, EventCount;
    public int ShadersCompiling, ShadersQueued, ShadersTotal, PipelinesTotal;
    public fixed byte CompilingNow[96];
}

/// <summary>The header's fixed facts and its live state at one moment.</summary>
sealed class TmState
{
    public uint Renderer, Flags, ProcessId;
    public long QpcFrequency;
    public string ModuleVersion = "", GameBuild = "", Map = "", CompilingNow = "";
    public int ShadersCompiling, ShadersQueued, ShadersTotal, PipelinesTotal;
    public bool SafeMode => (Flags & Tm.FlagSafeMode) != 0;
}

/// <summary>
/// Opens Local\GThruster64Telemetry.&lt;pid&gt; read-only and returns the frames and events
/// written since the last call. Follows telemetry.h's rules: the counter is read first
/// (acquire), only records in [count - capacity, count) are read, and a record is kept only if
/// its sequence number is its index before and after the copy and the writer had not reached
/// the record that reuses its slot by the end of the copy (count - capacity &lt; index): the
/// writer writes the sequence number last, so the second check catches a slot being rewritten.
/// The oldest record (index count - capacity) shares its slot with the record the writer fills
/// next, so it is always dropped: a reader a whole ring behind gets capacity - 1 records.
/// </summary>
sealed unsafe class TelemetryReader : IDisposable
{
    readonly MemoryMappedFile mmf;
    readonly MemoryMappedViewAccessor view;
    readonly byte* basePtr;
    readonly TmHeader* h;
    readonly TmFrame* frames;
    readonly TmEvent* events;

    public readonly int Pid;
    public long NextFrame, NextEvent;
    /// <summary>Records overwritten before they were read (the reader fell behind).</summary>
    public long FramesLost, EventsLost;
    /// <summary>Records dropped because the writer was rewriting their slot during the copy.</summary>
    public long FramesTorn, EventsTorn;

    TelemetryReader(int pid, MemoryMappedFile m, MemoryMappedViewAccessor v)
    {
        Pid = pid; mmf = m; view = v;
        byte* p = null;
        view.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
        basePtr = p + view.PointerOffset;
        h = (TmHeader*)basePtr;
        frames = (TmFrame*)(basePtr + Tm.FramesOffset);
        events = (TmEvent*)(basePtr + Tm.EventsOffset);
    }

    /// <summary>The game's block, or null with the reason (not published yet, wrong version...).</summary>
    public static TelemetryReader Open(int pid, out string why)
    {
        MemoryMappedFile m = null;
        MemoryMappedViewAccessor v = null;
        try
        {
            m = MemoryMappedFile.OpenExisting(Tm.BlockName(pid), MemoryMappedFileRights.Read);
            v = m.CreateViewAccessor(0, 0, MemoryMappedFileAccess.Read);
            if (v.Capacity < Tm.BlockSize) { why = $"block too small ({v.Capacity} < {Tm.BlockSize})"; v.Dispose(); m.Dispose(); return null; }
            var r = new TelemetryReader(pid, m, v);
            uint magic = Volatile.Read(ref r.h->Magic);
            if (magic != Tm.Magic) { why = magic == 0 ? "telemetry not ready" : $"bad magic 0x{magic:x8}"; r.Dispose(); return null; }
            if (r.h->Version != Tm.Version) { why = $"telemetry version {r.h->Version}, this tool reads {Tm.Version}"; r.Dispose(); return null; }
            if (r.h->FrameCapacity != Tm.FrameCapacity || r.h->EventCapacity != Tm.EventCapacity)
            { why = $"unexpected capacities {r.h->FrameCapacity}/{r.h->EventCapacity}"; r.Dispose(); return null; }
            why = null;
            return r;
        }
        catch (FileNotFoundException) { why = "no telemetry (module not loaded, or an older module)"; }
        catch (Exception ex) { why = ex.Message; }
        v?.Dispose(); m?.Dispose();
        return null;
    }

    public long FrameCount => Volatile.Read(ref h->FrameCount);
    public long EventCount => Volatile.Read(ref h->EventCount);

    /// <summary>Continue from now on: earlier records are not returned.</summary>
    public void SkipToNow() { NextFrame = FrameCount; NextEvent = EventCount; }

    /// <summary>Continue from the oldest record still in the rings.</summary>
    public void FromOldest()
    {
        NextFrame = Math.Max(0, FrameCount - Tm.FrameCapacity);
        NextEvent = Math.Max(0, EventCount - Tm.EventCapacity);
    }

    public TmState State()
    {
        var s = new TmState
        {
            Renderer = h->Renderer, Flags = h->Flags, ProcessId = h->ProcessId, QpcFrequency = h->QpcFrequency,
            ModuleVersion = Tm.Str(h->ModuleVersion, 16), GameBuild = Tm.Str(h->GameBuild, 32), Map = Tm.Str(h->Map, 64),
            ShadersCompiling = Volatile.Read(ref h->ShadersCompiling), ShadersQueued = Volatile.Read(ref h->ShadersQueued),
            ShadersTotal = Volatile.Read(ref h->ShadersTotal), PipelinesTotal = Volatile.Read(ref h->PipelinesTotal),
        };
        s.CompilingNow = s.ShadersCompiling > 0 ? Tm.Str(h->CompilingNow, 96) : "";
        return s;
    }

    /// <summary>Appends the frames written since the last call; returns how many.</summary>
    public int ReadFrames(List<TmFrame> into)
    {
        long count = FrameCount;
        if (count < NextFrame) NextFrame = count;          // a new writer started over
        long first = Math.Max(NextFrame, count - Tm.FrameCapacity);
        FramesLost += first - NextFrame;
        int n = 0;
        for (long i = first; i < count; i++)
        {
            var slot = frames + (int)(i % Tm.FrameCapacity);
            long s1 = Volatile.Read(ref slot->Seq);
            var copy = *slot;
            Interlocked.MemoryBarrier();
            long s2 = Volatile.Read(ref slot->Seq);
            long c2 = Volatile.Read(ref h->FrameCount);
            if (s1 != i || s2 != i || c2 - Tm.FrameCapacity >= i)
            {
                if (s1 == i || c2 - Tm.FrameCapacity >= i) FramesTorn++; else FramesLost++;
                continue;
            }
            into.Add(copy); n++;
        }
        NextFrame = count;
        return n;
    }

    /// <summary>Appends the events written since the last call; returns how many.</summary>
    public int ReadEvents(List<TmEvent> into)
    {
        long count = EventCount;
        if (count < NextEvent) NextEvent = count;
        long first = Math.Max(NextEvent, count - Tm.EventCapacity);
        EventsLost += first - NextEvent;
        int n = 0;
        for (long i = first; i < count; i++)
        {
            var slot = events + (int)(i % Tm.EventCapacity);
            long s1 = Volatile.Read(ref slot->Seq);
            var copy = *slot;
            Interlocked.MemoryBarrier();
            long s2 = Volatile.Read(ref slot->Seq);
            long c2 = Volatile.Read(ref h->EventCount);
            if (s1 != i || s2 != i || c2 - Tm.EventCapacity >= i)
            {
                if (s1 == i || c2 - Tm.EventCapacity >= i) EventsTorn++; else EventsLost++;
                continue;
            }
            into.Add(copy); n++;
        }
        NextEvent = count;
        return n;
    }

    public void Dispose()
    {
        try { view.SafeMemoryMappedViewHandle.ReleasePointer(); } catch { }
        view.Dispose();
        mmf.Dispose();
    }
}

/// <summary>
/// Creates a telemetry block and writes to it the way the module does. Only for tests and the
/// fake-telemetry debug command.
/// </summary>
sealed unsafe class TelemetryWriter : IDisposable
{
    readonly MemoryMappedFile mmf;
    readonly MemoryMappedViewAccessor view;
    readonly byte* basePtr;
    readonly TmHeader* h;
    readonly TmFrame* frames;
    readonly TmEvent* events;

    public TelemetryWriter(int pid, uint renderer = Tm.RendererD3D12, string moduleVersion = "0.0.0-test",
        string gameBuild = "test-build", string map = "gm_construct", uint flags = Tm.FlagRenderThread)
    {
        mmf = MemoryMappedFile.CreateNew(Tm.BlockName(pid), Tm.BlockSize);
        view = mmf.CreateViewAccessor(0, 0, MemoryMappedFileAccess.ReadWrite);
        byte* p = null;
        view.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
        basePtr = p + view.PointerOffset;
        h = (TmHeader*)basePtr;
        frames = (TmFrame*)(basePtr + Tm.FramesOffset);
        events = (TmEvent*)(basePtr + Tm.EventsOffset);
        for (int i = 0; i < Tm.FrameCapacity; i++) frames[i].Seq = -1;
        for (int i = 0; i < Tm.EventCapacity; i++) events[i].Seq = -1;
        h->Version = Tm.Version;
        h->FrameCapacity = Tm.FrameCapacity;
        h->EventCapacity = Tm.EventCapacity;
        h->QpcFrequency = Stopwatch.Frequency;
        h->Renderer = renderer;
        h->Flags = flags;
        h->ProcessId = (uint)pid;
        Tm.SetStr(h->ModuleVersion, 16, moduleVersion);
        Tm.SetStr(h->GameBuild, 32, gameBuild);
        Tm.SetStr(h->Map, 64, map);
        Volatile.Write(ref h->Magic, Tm.Magic);           // last: the block is ready
    }

    public long FrameCount => h->FrameCount;
    public long EventCount => h->EventCount;

    /// <summary>Writes the next frame (its Seq and QpcEnd are set here when QpcEnd is 0).</summary>
    public void WriteFrame(TmFrame f)
    {
        long i = h->FrameCount;
        var slot = frames + (int)(i % Tm.FrameCapacity);
        if (f.QpcEnd == 0) f.QpcEnd = Stopwatch.GetTimestamp();
        f.Seq = slot->Seq;                                // the record first, its sequence number last
        *slot = f;
        Volatile.Write(ref slot->Seq, i);
        Volatile.Write(ref h->FrameCount, i + 1);         // then the counter (release)
    }

    public void WriteEvent(uint kind, float ms, int a, int b, string name, long qpc = 0)
    {
        long i = h->EventCount;
        var slot = events + (int)(i % Tm.EventCapacity);
        var e = new TmEvent { Seq = slot->Seq, Qpc = qpc != 0 ? qpc : Stopwatch.GetTimestamp(), Kind = kind, Ms = ms, A = a, B = b };
        e.NameText = name;
        *slot = e;
        Volatile.Write(ref slot->Seq, i);
        Volatile.Write(ref h->EventCount, i + 1);
    }

    public void SetLive(int compiling, int queued, int total, int pipelines, string compilingNow)
    {
        Tm.SetStr(h->CompilingNow, 96, compilingNow);
        Volatile.Write(ref h->ShadersCompiling, compiling);
        Volatile.Write(ref h->ShadersQueued, queued);
        Volatile.Write(ref h->ShadersTotal, total);
        Volatile.Write(ref h->PipelinesTotal, pipelines);
    }

    public void SetMap(string map) => Tm.SetStr(h->Map, 64, map);

    // ---- test hooks: the states a reader can meet while the module writes
    /// <summary>Rewrites the slot of frame index without its sequence number or the counter, as a writer does mid-record.</summary>
    public void BeginFrameWithoutCommit(long index, TmFrame f)
    {
        var slot = frames + (int)(index % Tm.FrameCapacity);
        f.Seq = slot->Seq;
        *slot = f;
    }
    public void SetFrameSeq(long index, long seq) => Volatile.Write(ref frames[(int)(index % Tm.FrameCapacity)].Seq, seq);
    public void SetFrameCount(long count) => Volatile.Write(ref h->FrameCount, count);

    public void Dispose()
    {
        try { view.SafeMemoryMappedViewHandle.ReleasePointer(); } catch { }
        view.Dispose();
        mmf.Dispose();
    }
}
