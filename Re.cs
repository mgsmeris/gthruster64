using System.Buffers.Binary;
using System.Text;
using Iced.Intel;

namespace GThruster64;

/// <summary>
/// Static look at one function in a game DLL, to match it against Source SDK 2013 /
/// LuaJIT source: the strings it references, what it calls (exports, imports, sub_),
/// who calls it, and the strings one level down.
/// </summary>
sealed class PeImage
{
    public readonly string Path;
    public readonly byte[] Image;       // mapped by RVA
    public readonly ulong ImageBase;
    public readonly uint[] FuncBegin, FuncEnd;
    public readonly Dictionary<uint, string> Exports = new();
    public readonly Dictionary<uint, string> Imports = new(); // IAT slot RVA -> dll!name
    readonly List<(uint va, uint size, uint chars)> sections = new();

    public PeImage(string path)
    {
        Path = path;
        var b = File.ReadAllBytes(path);
        int pe = BinaryPrimitives.ReadInt32LittleEndian(b.AsSpan(0x3C));
        int coff = pe + 4;
        int nSec = BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(coff + 2));
        int optSize = BinaryPrimitives.ReadUInt16LittleEndian(b.AsSpan(coff + 16));
        int opt = coff + 20;
        ImageBase = BinaryPrimitives.ReadUInt64LittleEndian(b.AsSpan(opt + 24));
        uint sizeOfImage = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(opt + 56));
        int dirs = opt + 112;
        Image = new byte[sizeOfImage];
        int headers = (int)BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(opt + 60));
        Array.Copy(b, Image, Math.Min(headers, b.Length));
        for (int i = 0; i < nSec; i++)
        {
            int s = opt + optSize + i * 40;
            uint va = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 12));
            uint vsize = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 8));
            uint rawSize = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 16));
            uint raw = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 20));
            uint chars = BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(s + 36));
            int n = (int)Math.Min(rawSize, vsize == 0 ? rawSize : vsize);
            if (raw + n > b.Length) n = Math.Max(0, b.Length - (int)raw);
            if (va + n > Image.Length) n = Math.Max(0, Image.Length - (int)va);
            Array.Copy(b, raw, Image, va, n);
            sections.Add((va, Math.Max(vsize, rawSize), chars));
        }

        uint Dir(int i) => BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(dirs + i * 8));
        uint DirSize(int i) => BinaryPrimitives.ReadUInt32LittleEndian(b.AsSpan(dirs + i * 8 + 4));
        uint U32(uint rva) => BinaryPrimitives.ReadUInt32LittleEndian(Image.AsSpan((int)rva));
        ulong U64(uint rva) => BinaryPrimitives.ReadUInt64LittleEndian(Image.AsSpan((int)rva));

        // exports
        uint exp = Dir(0);
        if (exp != 0)
        {
            uint nNames = U32(exp + 24), funcs = U32(exp + 28), names = U32(exp + 32), ords = U32(exp + 36);
            for (uint i = 0; i < nNames; i++)
            {
                uint nameRva = U32(names + i * 4);
                ushort ord = BinaryPrimitives.ReadUInt16LittleEndian(Image.AsSpan((int)(ords + i * 2)));
                Exports.TryAdd(U32(funcs + ord * 4u), CStr(nameRva));
            }
        }
        // imports
        uint imp = Dir(1);
        if (imp != 0)
            for (uint d = imp; U32(d + 12) != 0; d += 20)
            {
                var dll = System.IO.Path.GetFileNameWithoutExtension(CStr(U32(d + 12))).ToLowerInvariant();
                uint ilt = U32(d) != 0 ? U32(d) : U32(d + 16), iat = U32(d + 16);
                for (uint k = 0; ; k++)
                {
                    ulong e = U64(ilt + k * 8);
                    if (e == 0) break;
                    string name = (e & 0x8000000000000000UL) != 0 ? $"#{e & 0xFFFF}" : CStr((uint)e + 2);
                    Imports[iat + k * 8] = $"{dll}!{name}";
                }
            }
        // .pdata
        uint pd = Dir(3), pdSize = DirSize(3);
        var begins = new List<uint>(); var ends = new List<uint>();
        for (uint i = 0; i + 12 <= pdSize; i += 12)
        {
            uint bgn = U32(pd + i), end = U32(pd + i + 4);
            if (bgn != 0) { begins.Add(bgn); ends.Add(end); }
        }
        FuncBegin = begins.ToArray(); FuncEnd = ends.ToArray();
        Array.Sort(FuncBegin, FuncEnd);
    }

    public string CStr(uint rva)
    {
        int end = (int)rva;
        while (end < Image.Length && Image[end] != 0) end++;
        return Encoding.ASCII.GetString(Image, (int)rva, end - (int)rva);
    }

    public bool IsExec(uint rva) => sections.Any(s => rva >= s.va && rva < s.va + s.size && (s.chars & 0x20000000) != 0);
    public bool IsData(uint rva) => sections.Any(s => rva >= s.va && rva < s.va + s.size && (s.chars & 0x20000000) == 0);

    /// <summary>All unwind ranges of the function that starts at begin (chained entries share a start).</summary>
    public (uint begin, uint end) Bounds(uint rva)
    {
        int lo = 0, hi = FuncBegin.Length;
        while (lo < hi) { int m = (lo + hi) >> 1; if (FuncBegin[m] <= rva) lo = m + 1; else hi = m; }
        int i = lo - 1;
        return i >= 0 && rva < FuncEnd[i] ? (FuncBegin[i], FuncEnd[i]) : (rva, rva + 0x40);
    }

    public string NameOf(uint rva) => Exports.TryGetValue(rva, out var n) ? n : $"sub_{Bounds(rva).begin:X}";

    /// <summary>Printable string at rva (ASCII, or UTF-16 for wide strings), else null.</summary>
    public string StringAt(uint rva)
    {
        if (!IsData(rva) || rva >= Image.Length) return null;
        int i = (int)rva, n = 0;
        while (i + n < Image.Length && Image[i + n] >= 0x20 && Image[i + n] < 0x7F && n < 300) n++;
        if (n >= 4 && i + n < Image.Length && Image[i + n] == 0) return Encoding.ASCII.GetString(Image, i, n);
        // UTF-16LE
        n = 0;
        while (i + n * 2 + 1 < Image.Length && Image[i + n * 2] >= 0x20 && Image[i + n * 2] < 0x7F && Image[i + n * 2 + 1] == 0 && n < 300) n++;
        if (n >= 4) return "L\"" + Encoding.Unicode.GetString(Image, i, n * 2) + "\"";
        return null;
    }

    public IEnumerable<Instruction> Decode(uint begin, uint end)
    {
        var reader = new ByteArrayCodeReader(Image, (int)begin, (int)(end - begin));
        var dec = Iced.Intel.Decoder.Create(64, reader, ImageBase + begin);
        while (dec.IP < ImageBase + end)
        {
            dec.Decode(out var ins);
            if (ins.IsInvalid) yield break;
            yield return ins;
        }
    }

    public uint Rva(ulong va) => (uint)(va - ImageBase);
}

static class Re
{
    static readonly string[] SearchDirs =
    {
        @"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\bin\win64",
        @"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\garrysmod\bin\win64",
        @"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\garrysmod\bin",
        @"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\bin",
    };

    public static string FindDll(string name)
    {
        if (File.Exists(name)) return Path.GetFullPath(name);
        var file = name.EndsWith(".dll", StringComparison.OrdinalIgnoreCase) ? name : name + ".dll";
        foreach (var d in SearchDirs) { var p = Path.Combine(d, file); if (File.Exists(p)) return p; }
        throw new FileNotFoundException($"{file} not found in the GMod folders");
    }

    /// <summary>gthruster64 re module!sub_1DF188 [--callers]</summary>
    public static void Run(string target, bool callers, bool dis = false, uint len = 0)
    {
        var parts = target.Split('!');
        var img = new PeImage(FindDll(parts[0]));
        var fn = parts.Length > 1 ? parts[1] : "";
        uint rva = fn.StartsWith("sub_") || fn.StartsWith("loc_") ? Convert.ToUInt32(fn[4..], 16)
                 : img.Exports.FirstOrDefault(kv => kv.Value == fn).Key;
        if (rva == 0) throw new Exception($"can't resolve {target}");
        var (begin, end) = img.Bounds(rva);
        if (len > 0) { begin = rva; end = rva + len; dis = true; }   // raw range: functions split into chunks
        Console.WriteLine($"{Path.GetFileName(img.Path)}!{img.NameOf(begin)}  rva {begin:X}-{end:X}  ({end - begin} bytes)");

        if (dis)
        {
            foreach (var ins in img.Decode(begin, end))
            {
                var note = ins.IsIPRelativeMemoryOperand ? $"   ; rva {img.Rva(ins.IPRelativeMemoryAddress):X} {img.StringAt(img.Rva(ins.IPRelativeMemoryAddress))}"
                         : ins.Op0Kind == OpKind.NearBranch64 ? $"   ; {img.NameOf(img.Rva(ins.NearBranchTarget))}" : "";
                Console.WriteLine($"    {img.Rva(ins.IP):X6}  {ins}{note}");
            }
            return;
        }
        var (strings, calls) = Scan(img, begin, end);
        Console.WriteLine("\n  strings:");
        foreach (var s in strings.Distinct().Take(40)) Console.WriteLine($"    \"{s}\"");
        Console.WriteLine("\n  calls:");
        foreach (var c in calls.GroupBy(x => x).OrderByDescending(g => g.Count()).Take(40))
            Console.WriteLine($"    {c.Count(),3}x {c.Key}");

        Console.WriteLine("\n  strings in direct callees:");
        foreach (var callee in calls.Where(c => c.StartsWith("sub_")).Distinct().Take(25))
        {
            uint crva = Convert.ToUInt32(callee[4..], 16);
            var (cb, ce) = img.Bounds(crva);
            var (cs, _) = Scan(img, cb, ce);
            if (cs.Count > 0) Console.WriteLine($"    {callee}: " + string.Join(" | ", cs.Distinct().Take(6).Select(s => $"\"{Trunc(s)}\"")));
        }

        if (callers)
        {
            Console.WriteLine("\n  callers:");
            var found = new Dictionary<uint, int>();
            for (int i = 0; i < img.FuncBegin.Length; i++)
            {
                if (i > 0 && img.FuncBegin[i] == img.FuncBegin[i - 1]) continue;
                foreach (var ins in img.Decode(img.FuncBegin[i], img.FuncEnd[i]))
                    if ((ins.FlowControl == FlowControl.Call || ins.FlowControl == FlowControl.UnconditionalBranch) &&
                        ins.Op0Kind == OpKind.NearBranch64 && img.Rva(ins.NearBranchTarget) == begin)
                        found[img.FuncBegin[i]] = found.GetValueOrDefault(img.FuncBegin[i]) + 1;
            }
            foreach (var kv in found.OrderBy(k => k.Key).Take(40))
            {
                var (cb, ce) = img.Bounds(kv.Key);
                var (cs, _) = Scan(img, cb, ce);
                Console.WriteLine($"    {img.NameOf(kv.Key)}" + (cs.Count > 0 ? "  " + string.Join(" | ", cs.Distinct().Take(4).Select(s => $"\"{Trunc(s)}\"")) : ""));
            }
            if (found.Count == 0) Console.WriteLine("    (none direct: likely called through a vtable or function pointer)");
        }
    }

/// <summary>gthruster64 restr module text: functions that reference a string containing text.</summary>
    public static void StrRefs(string module, string text)
    {
        var img = new PeImage(FindDll(module));
        for (int i = 0; i < img.FuncBegin.Length; i++)
        {
            if (i > 0 && img.FuncBegin[i] == img.FuncBegin[i - 1]) continue;
            foreach (var ins in img.Decode(img.FuncBegin[i], img.FuncEnd[i]))
            {
                if (!ins.IsIPRelativeMemoryOperand) continue;
                var str = img.StringAt(img.Rva(ins.IPRelativeMemoryAddress));
                if (str != null && str.Contains(text))
                    Console.WriteLine($"  {img.NameOf(img.FuncBegin[i])}  at {img.Rva(ins.IP):X}  \"{Trunc(str)}\"");
            }
        }
    }

    /// <summary>gthruster64 rexref module RVA [LEN]: instructions that reference data in [RVA, RVA+LEN).</summary>
    public static void DataRefs(string module, uint rva, uint len)
    {
        var img = new PeImage(FindDll(module));
        for (int i = 0; i < img.FuncBegin.Length; i++)
        {
            if (i > 0 && img.FuncBegin[i] == img.FuncBegin[i - 1]) continue;
            foreach (var ins in img.Decode(img.FuncBegin[i], img.FuncEnd[i]))
            {
                if (!ins.IsIPRelativeMemoryOperand) continue;
                uint t = img.Rva(ins.IPRelativeMemoryAddress);
                if (t >= rva && t < rva + len)
                    Console.WriteLine($"  {img.NameOf(img.FuncBegin[i])}  at {img.Rva(ins.IP):X}  {ins}");
            }
        }
    }

    static string Trunc(string s) => s.Length > 60 ? s[..57] + "..." : s;

    static (List<string> strings, List<string> calls) Scan(PeImage img, uint begin, uint end)
    {
        var strings = new List<string>();
        var calls = new List<string>();
        foreach (var ins in img.Decode(begin, end))
        {
            if (ins.IsIPRelativeMemoryOperand)
            {
                uint t = img.Rva(ins.IPRelativeMemoryAddress);
                if (ins.FlowControl == FlowControl.IndirectCall || ins.FlowControl == FlowControl.IndirectBranch)
                {
                    if (img.Imports.TryGetValue(t, out var imp)) calls.Add(imp);
                }
                else if (img.Imports.TryGetValue(t, out var impRef)) calls.Add("&" + impRef);
                else if (img.StringAt(t) is { } s) strings.Add(s);
            }
            if (ins.FlowControl == FlowControl.Call && ins.Op0Kind == OpKind.NearBranch64)
                calls.Add(img.NameOf(img.Rva(ins.NearBranchTarget)));
            else if (ins.FlowControl == FlowControl.Call) calls.Add("[indirect / virtual]");
        }
        return (strings, calls);
    }
}
