using System.Buffers.Binary;
using System.Runtime.InteropServices;
using System.Text;

namespace GThruster64;

/// <summary>
/// Names code addresses without PDBs: function bounds come from the x64 .pdata
/// table, names from the export table. Unexported functions get a stable
/// "sub_RVA" name, which stays the same as long as the DLL build does.
/// A module whose .pdb lies beside it (gthruster64-ingame.pdb) is named from the
/// PDB through the system's DbgHelp, which loads it only when its signature
/// matches the DLL.
/// </summary>
sealed class PeSymbols
{
    readonly uint[] funcBegin = Array.Empty<uint>();
    readonly uint[] funcEnd = Array.Empty<uint>();
    readonly Dictionary<uint, string> exports = new();
    readonly uint[] exportRvas = Array.Empty<uint>();
    public bool Loaded { get; }
    readonly Pdb pdb;
    public string Stats => $"{funcBegin.Length} functions, {exports.Count} exports{(pdb != null ? ", PDB symbols" : "")}";

    static readonly Dictionary<string, PeSymbols> cache = new(StringComparer.OrdinalIgnoreCase);

    public static PeSymbols For(string path)
    {
        if (string.IsNullOrEmpty(path)) return Empty;
        lock (cache)
        {
            if (!cache.TryGetValue(path, out var s)) cache[path] = s = new PeSymbols(path);
            return s;
        }
    }

    static readonly PeSymbols Empty = new(null);

    PeSymbols(string path)
    {
        if (path == null || !File.Exists(path)) return;
        try
        {
            var b = File.ReadAllBytes(path);
            int pe = BinaryPrimitives.ReadInt32LittleEndian(b.AsSpan(0x3C));
            if (BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(pe)) != 0x00004550) return;
            int coff = pe + 4;
            int nSections = BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(coff + 2));
            int optSize = BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(coff + 16));
            int opt = coff + 20;
            ushort magic = BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(opt));
            int dirs = opt + (magic == 0x20B ? 112 : 96);
            int secTable = opt + optSize;

            var sections = new (uint va, uint vsize, uint raw, uint rawSize)[nSections];
            for (int i = 0; i < nSections; i++)
            {
                int s = secTable + i * 40;
                sections[i] = (
                    BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 12)),
                    BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 8)),
                    BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 20)),
                    BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 16)));
            }
            int Off(uint rva)
            {
                foreach (var s in sections)
                    if (rva >= s.va && rva < s.va + Math.Max(s.vsize, s.rawSize))
                        return (int)(rva - s.va + s.raw);
                return -1;
            }

            // exports
            uint expRva = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(dirs));
            int exp = expRva != 0 ? Off(expRva) : -1;
            if (exp > 0)
            {
                int nNames = BinaryPrimitives.ReadInt32LittleEndian(b.AsSpan(exp + 24));
                int funcs = Off(BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(exp + 28)));
                int names = Off(BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(exp + 32)));
                int ords = Off(BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(exp + 36)));
                for (int i = 0; i < nNames && funcs > 0 && names > 0 && ords > 0; i++)
                {
                    int nameOff = Off(BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(names + i * 4)));
                    int ord = BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(ords + i * 2));
                    uint rva = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(funcs + ord * 4));
                    if (nameOff < 0) continue;
                    int end = Array.IndexOf(b, (byte)0, nameOff);
                    var name = Encoding.ASCII.GetString(b, nameOff, end - nameOff);
                    exports.TryAdd(rva, name);
                }
                exportRvas = exports.Keys.OrderBy(x => x).ToArray();
            }

            // .pdata (exception directory, index 3): RUNTIME_FUNCTION { begin, end, unwind }
            if (magic == 0x20B)
            {
                uint pdRva = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(dirs + 3 * 8));
                uint pdSize = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(dirs + 3 * 8 + 4));
                int pd = pdRva != 0 ? Off(pdRva) : -1;
                if (pd > 0)
                {
                    int n = (int)(pdSize / 12);
                    var begins = new List<uint>(n);
                    var ends = new List<uint>(n);
                    for (int i = 0; i < n; i++)
                    {
                        int e = pd + i * 12;
                        if (e + 12 > b.Length) break;
                        uint begin = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(e));
                        uint endRva = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(e + 4));
                        if (begin == 0) continue;
                        begins.Add(begin);
                        ends.Add(endRva);
                    }
                    funcBegin = begins.ToArray();
                    funcEnd = ends.ToArray();
                    Array.Sort(funcBegin, funcEnd);
                }
            }
            Loaded = true;
            pdb = Pdb.Open(path);
        }
        catch
        {
            Loaded = false;
        }
    }

    /// <summary>Name for a module-relative address.</summary>
    public string Name(uint rva)
    {
        if (pdb != null && pdb.Name(rva) is string named) return named;
        // Containing function from .pdata.
        int i = UpperBound(funcBegin, rva) - 1;
        if (i >= 0 && rva < funcEnd[i])
        {
            uint begin = funcBegin[i];
            return exports.TryGetValue(begin, out var n) ? n : $"sub_{begin:X}";
        }
        // Leaf function without unwind info: nearest export if close, else page.
        int j = UpperBound(exportRvas, rva) - 1;
        if (j >= 0 && rva - exportRvas[j] < 0x400) return exports[exportRvas[j]];
        return $"loc_{rva & ~0xFFu:X}";
    }

    static int UpperBound(uint[] a, uint v)
    {
        int lo = 0, hi = a.Length;
        while (lo < hi)
        {
            int m = (lo + hi) >> 1;
            if (a[m] <= v) lo = m + 1; else hi = m;
        }
        return lo;
    }

    /// <summary>Function names from a PDB beside the module, through DbgHelp (not thread-safe: one lock).</summary>
    sealed class Pdb
    {
        static readonly object gate = new();
        static long nextHandle = 0x6774;
        const ulong Base = 0x10000000;
        readonly IntPtr process;
        readonly Dictionary<uint, string> names = new();

        Pdb(IntPtr process) { this.process = process; }

        public static Pdb Open(string path)
        {
            string pdbPath = Path.ChangeExtension(path, ".pdb");
            if (!File.Exists(pdbPath)) return null;
            lock (gate)
            {
                try
                {
                    var h = new IntPtr(Interlocked.Increment(ref nextHandle));
                    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
                    if (!SymInitializeW(h, Path.GetDirectoryName(Path.GetFullPath(path)), false)) return null;
                    ulong b = SymLoadModuleExW(h, IntPtr.Zero, path, null, Base, (uint)new FileInfo(path).Length, IntPtr.Zero, 0);
                    var info = new IMAGEHLP_MODULEW64 { SizeOfStruct = (uint)Marshal.SizeOf<IMAGEHLP_MODULEW64>() };
                    // SymPdb (3): the matching PDB was loaded; anything else (exports only) adds nothing
                    bool got = b != 0 && SymGetModuleInfoW64(h, b, ref info);
                    if (Environment.GetEnvironmentVariable("GT64_SYMDEBUG") == "1")
                        Console.Error.WriteLine($"pdb: base {b:X} info {got} type {info.SymType} err {Marshal.GetLastWin32Error()} pdb {info.LoadedPdbName}");
                    if (!got || info.SymType != 3) { SymCleanup(h); return null; }
                    return new Pdb(h);
                }
                catch { return null; }
            }
        }

        public string Name(uint rva)
        {
            lock (gate)
            {
                if (names.TryGetValue(rva, out var cached)) return cached;
                string name = null;
                var buf = Marshal.AllocHGlobal(SymbolInfoSize + MaxName * 2);
                try
                {
                    unsafe
                    {
                        new Span<byte>((void*)buf, SymbolInfoSize + MaxName * 2).Clear();
                        *(uint*)buf = SymbolInfoSize;              // SizeOfStruct
                        *(uint*)(buf + 80) = (uint)MaxName;              // MaxNameLen
                    }
                    if (SymFromAddrW(process, Base + rva, out _, buf))
                    {
                        int len = Marshal.ReadInt32(buf, 76);      // NameLen
                        name = Marshal.PtrToStringUni(buf + 84, Math.Min(len, MaxName));
                    }
                }
                finally { Marshal.FreeHGlobal(buf); }
                names[rva] = name;
                return name;
            }
        }

        const uint SYMOPT_UNDNAME = 0x2, SYMOPT_DEFERRED_LOADS = 0x4, SYMOPT_FAIL_CRITICAL_ERRORS = 0x200, SYMOPT_NO_PROMPTS = 0x80000;
        const int SymbolInfoSize = 88;     // SYMBOL_INFOW up to Name[1]
        const int MaxName = 512;

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct IMAGEHLP_MODULEW64
        {
            public uint SizeOfStruct; public ulong BaseOfImage; public uint ImageSize, TimeDateStamp, CheckSum, NumSyms, SymType;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string ModuleName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string ImageName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string LoadedImageName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string LoadedPdbName;
            public uint CVSig;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 780)] public string CVData;
            public uint PdbSig; public Guid PdbSig70; public uint PdbAge;
            public int PdbUnmatched, DbgUnmatched, LineNumbers, GlobalSymbols, TypeInfo, SourceIndexed, Publics;
            public uint MachineType, Reserved;
        }

        [DllImport("dbghelp.dll", SetLastError = true)] static extern uint SymSetOptions(uint options);
        [DllImport("dbghelp.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SymInitializeW(IntPtr h, string searchPath, bool invade);
        [DllImport("dbghelp.dll", SetLastError = true)] static extern bool SymCleanup(IntPtr h);
        [DllImport("dbghelp.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern ulong SymLoadModuleExW(IntPtr h, IntPtr file, string image, string module, ulong baseOfDll, uint dllSize, IntPtr data, uint flags);
        [DllImport("dbghelp.dll", SetLastError = true, CharSet = CharSet.Unicode)] static extern bool SymGetModuleInfoW64(IntPtr h, ulong addr, ref IMAGEHLP_MODULEW64 info);
        [DllImport("dbghelp.dll", SetLastError = true)] static extern bool SymFromAddrW(IntPtr h, ulong addr, out ulong displacement, IntPtr symbol);
    }
}
