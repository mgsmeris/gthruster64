namespace GThruster64;

record struct Sample(double T, int Tid, int Stack);
/// <summary>OutStack: stack of OldTid as it was switched out (where it blocked).
/// InStack: stack of NewTid as it was switched in (the same place, seen on resume).</summary>
record struct Switch(double T, int NewTid, int OldTid, int Reason, int OldState, int InStack, int OutStack);
record struct Ready(double T, int Awakened, int ReadierTid, int ReadierPid, int Stack);
record struct FileOp(double T, int Tid, string File, long Bytes, bool Disk, double DiskMs);
record struct Present(double T, int Tid, string Source);
record struct ModInfo(ulong Base, ulong End, string Path);
/// <summary>One LuaJIT profiler callback from gthruster64-ingame.dll: Vm is the VM state
/// (I interpreted, N JIT code, C in a C function, G garbage collector, J JIT compiler),
/// N the number of 1 ms samples it stands for.</summary>
record struct LuaSample(double T, byte Vm, int N, int Stack);
/// <summary>One timed LuaJIT GC call (≥0.25 ms) from gthruster64-ingame.dll; T is when it ended.</summary>
record struct GcEvent(double T, float Ms, long Heap, int Strings, string Phase);

/// <summary>
/// Everything the analysis needs from one trace, for one game process. Stacks are
/// interned (leaf first, raw addresses), so the whole thing caches to a small file and
/// re-analysis never touches the multi-GB .etl again.
/// </summary>
sealed class Capture
{
    const int Version = 4;

    public string ProcessName;
    public int Pid;
    public double IntervalMs;
    public double SessionStart = double.NaN, SessionStop = double.NaN;
    public List<Sample> Samples = new();
    public List<Switch> Switches = new();
    public List<Ready> Readies = new();
    public List<FileOp> Files = new();
    public List<Present> Presents = new();
    public List<double> Markers = new();
    public List<ulong[]> Stacks = new();
    public List<ModInfo> Modules = new();       // game process
    public List<ModInfo> KernelModules = new(); // drivers / ntoskrnl
    public Dictionary<int, string> ProcessNames = new();
    public Dictionary<string, int> Diag = new();
    public List<LuaSample> LuaSamples = new();
    public List<string> LuaStacks = new();
    public List<GcEvent> GcEvents = new();

    public static string CachePath(string etl) => Path.ChangeExtension(etl, ".pscache");

    public void Save(string path)
    {
        using var fs = new FileStream(path + ".tmp", FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20);
        using (var w = new BinaryWriter(fs))
        {
            w.Write(Version);
            w.Write(ProcessName); w.Write(Pid); w.Write(IntervalMs); w.Write(SessionStart); w.Write(SessionStop);
            w.Write(Samples.Count); foreach (var s in Samples) { w.Write(s.T); w.Write(s.Tid); w.Write(s.Stack); }
            w.Write(Switches.Count);
            foreach (var s in Switches) { w.Write(s.T); w.Write(s.NewTid); w.Write(s.OldTid); w.Write(s.Reason); w.Write(s.OldState); w.Write(s.InStack); w.Write(s.OutStack); }
            w.Write(Readies.Count);
            foreach (var r in Readies) { w.Write(r.T); w.Write(r.Awakened); w.Write(r.ReadierTid); w.Write(r.ReadierPid); w.Write(r.Stack); }
            w.Write(Files.Count);
            foreach (var f in Files) { w.Write(f.T); w.Write(f.Tid); w.Write(f.File ?? ""); w.Write(f.Bytes); w.Write(f.Disk); w.Write(f.DiskMs); }
            w.Write(Presents.Count); foreach (var p in Presents) { w.Write(p.T); w.Write(p.Tid); w.Write(p.Source); }
            w.Write(Markers.Count); foreach (var m in Markers) w.Write(m);
            w.Write(Stacks.Count);
            foreach (var st in Stacks) { w.Write(st.Length); foreach (var a in st) w.Write(a); }
            WriteMods(w, Modules); WriteMods(w, KernelModules);
            w.Write(ProcessNames.Count); foreach (var kv in ProcessNames) { w.Write(kv.Key); w.Write(kv.Value ?? ""); }
            w.Write(Diag.Count); foreach (var kv in Diag) { w.Write(kv.Key); w.Write(kv.Value); }
            w.Write(LuaSamples.Count); foreach (var s in LuaSamples) { w.Write(s.T); w.Write(s.Vm); w.Write(s.N); w.Write(s.Stack); }
            w.Write(LuaStacks.Count); foreach (var s in LuaStacks) w.Write(s);
            w.Write(GcEvents.Count); foreach (var g in GcEvents) { w.Write(g.T); w.Write(g.Ms); w.Write(g.Heap); w.Write(g.Strings); w.Write(g.Phase ?? ""); }
        }
        File.Move(path + ".tmp", path, overwrite: true);
    }

    static void WriteMods(BinaryWriter w, List<ModInfo> mods)
    {
        w.Write(mods.Count);
        foreach (var m in mods) { w.Write(m.Base); w.Write(m.End); w.Write(m.Path ?? ""); }
    }

    static List<ModInfo> ReadMods(BinaryReader r)
    {
        int n = r.ReadInt32(); var l = new List<ModInfo>(n);
        for (int i = 0; i < n; i++) l.Add(new(r.ReadUInt64(), r.ReadUInt64(), r.ReadString()));
        return l;
    }

    public static Capture Load(string path)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20);
        using var r = new BinaryReader(fs);
        if (r.ReadInt32() != Version) return null;
        var c = new Capture
        {
            ProcessName = r.ReadString(), Pid = r.ReadInt32(), IntervalMs = r.ReadDouble(),
            SessionStart = r.ReadDouble(), SessionStop = r.ReadDouble(),
        };
        int n = r.ReadInt32(); c.Samples.Capacity = n;
        for (int i = 0; i < n; i++) c.Samples.Add(new(r.ReadDouble(), r.ReadInt32(), r.ReadInt32()));
        n = r.ReadInt32(); c.Switches.Capacity = n;
        for (int i = 0; i < n; i++) c.Switches.Add(new(r.ReadDouble(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32()));
        n = r.ReadInt32(); c.Readies.Capacity = n;
        for (int i = 0; i < n; i++) c.Readies.Add(new(r.ReadDouble(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32(), r.ReadInt32()));
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.Files.Add(new(r.ReadDouble(), r.ReadInt32(), r.ReadString(), r.ReadInt64(), r.ReadBoolean(), r.ReadDouble()));
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.Presents.Add(new(r.ReadDouble(), r.ReadInt32(), r.ReadString()));
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.Markers.Add(r.ReadDouble());
        n = r.ReadInt32(); c.Stacks.Capacity = n;
        for (int i = 0; i < n; i++)
        {
            var st = new ulong[r.ReadInt32()];
            for (int k = 0; k < st.Length; k++) st[k] = r.ReadUInt64();
            c.Stacks.Add(st);
        }
        c.Modules = ReadMods(r); c.KernelModules = ReadMods(r);
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.ProcessNames[r.ReadInt32()] = r.ReadString();
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.Diag[r.ReadString()] = r.ReadInt32();
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.LuaSamples.Add(new(r.ReadDouble(), r.ReadByte(), r.ReadInt32(), r.ReadInt32()));
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.LuaStacks.Add(r.ReadString());
        n = r.ReadInt32();
        for (int i = 0; i < n; i++) c.GcEvents.Add(new(r.ReadDouble(), r.ReadSingle(), r.ReadInt64(), r.ReadInt32(), r.ReadString()));
        return c;
    }
}
