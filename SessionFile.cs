using System.Buffers.Binary;
using System.Runtime.InteropServices;
using System.Text;

namespace GThruster64;

/// <summary>
/// Reads a session file (*.g64s) the module wrote; the format is described in native/session/format.h.
/// A file cut off by a crash reads up to its last whole block.
/// </summary>
sealed class SessionFile
{
    public const string Extension = ".g64s";
    public const double TimeUnitsPerMs = 10000, MomentsPerSecond = 100000;

    [Flags]
    public enum FrameFlags : uint
    {
        Loading = 1, MenuOpen = 2, Unfocused = 4, NoStages = 8, LimiterSeen = 16, PresentsItself = 32, Slow = 64, QueueKnown = 128, WaitsKnown = 256,
        NotPlay = Loading | MenuOpen | Unfocused,
    }

    /// <summary>One of the three tables: 32-bit cells, columns found by name.</summary>
    public sealed class Table
    {
        readonly Dictionary<string, List<uint>> columns = new();
        readonly List<List<uint>> order = new();
        public readonly List<string> Names = new();
        public int Rows { get; private set; }

        public void AddColumn(string name)
        {
            var cells = new List<uint>();
            if (columns.TryAdd(name, cells)) Names.Add(name);
            order.Add(cells);
        }
        /// <summary>Cells column by column, and of each column first the lowest bytes of all rows.</summary>
        public void AddRows(ReadOnlySpan<byte> cells, int rows)
        {
            if (rows < 0 || (long)rows * order.Count * 4 != cells.Length) throw new InvalidDataException("rows do not fit their columns");
            for (int c = 0; c < order.Count; c++)
                for (int r = 0; r < rows; r++)
                {
                    uint v = 0;
                    for (int b = 0; b < 4; b++) v |= (uint)cells[(c * 4 + b) * rows + r] << (8 * b);
                    order[c].Add(v);
                }
            Rows += rows;
        }
        /// <summary>A column this file does not have reads as zeros, so older files stay readable.</summary>
        public uint this[string column, int row] => columns.TryGetValue(column, out var c) ? c[row] : 0;
        public bool Has(string column) => columns.ContainsKey(column);
        public double Ms(string column, int row) => this[column, row] / TimeUnitsPerMs;
    }

    public sealed record Module(ulong Base, uint Size, uint Timestamp, string Path);
    public sealed record LuaRow(byte Kind, byte Realm, bool Counted, string Name, string Source, int Line);
    public readonly record struct LuaCells(uint Calls, uint Inclusive, uint Exclusive, uint Worst, uint Interpreted, uint Samples, uint Bytes);
    public sealed record LuaSecond(uint Time, List<(uint Row, LuaCells Cells)> Rows);
    public sealed record Scope(int Parent, byte Stage, string Name, uint Calls, double Ms);
    public sealed record ThreadStacks(byte Kind, int Samples, List<(uint Stack, int Samples)> Stacks);
    public sealed record SlowFrame(uint Number, double Ms, double SuspendedMs, bool Whole, List<Scope> Scopes, List<ThreadStacks> Threads, List<(uint Row, LuaCells Cells)> Lua);
    /// <summary>The game thread while a slow frame was sampled: how often and how long the sampler stopped it for a stack, and of the time from its first stack in the frame to its last, how much of it the thread had a processor.</summary>
    public sealed record GameThread(int Stops, double StoppedMs, double LongestStopMs, double WatchedMs, double RanMs);
    public enum EventKind : byte { Marker = 1, State = 2, Note = 3 }
    public sealed record Event(uint Time, EventKind Kind, string Text);
    public sealed record GpuPasses(uint Time, uint Frames, List<(string Name, double Ms)> Passes);

    /// <summary>native/session/sources.h: refused: something stood in its way, and Came is what came before that; empty: nothing did, and nothing came.</summary>
    public enum SourceState : byte { Working = 1, Empty = 2, Refused = 3 }
    public sealed record Source(string Label, SourceState State, uint Came, string Reason);
    public const byte UnknownStage = 0xFF;
    /// <summary>What the game thread was in at a moment chosen at random.</summary>
    public readonly record struct Moment(uint Time, byte Stage, string Scope, uint Stack);

    public string Path = "";
    public DateTime StartedUtc;
    /// <summary>Closed by the game; false: cut off, or still being written.</summary>
    public bool Ended;
    public readonly Dictionary<string, string> Info = new();
    public readonly Table Frames = new(), Presents = new(), Seconds = new();
    public readonly Dictionary<uint, ulong[]> Stacks = new();
    public readonly List<List<Module>> ModuleLists = new();
    public readonly Dictionary<uint, LuaRow> LuaRows = new();
    public readonly List<LuaSecond> LuaSeconds = new();
    public readonly List<SlowFrame> SlowFrames = new();
    /// <summary>By the slow frame's number; recordings made before the stops were timed have none.</summary>
    public readonly Dictionary<uint, GameThread> GameThreads = new();
    public readonly List<Event> Events = new();
    public readonly List<GpuPasses> Gpu = new();
    /// <summary>By name, as they were at the end of the file. Empty in files from before there were any.</summary>
    public readonly Dictionary<string, Source> Sources = new();
    public readonly List<Moment> Moments = new();
    readonly Dictionary<uint, string> names = new();

    const uint FileMagic = 0x53343647, BlockMagic = 0x42343647, Version = 1;
    const int FileHeaderSize = 16, BlockHeaderSize = 20, MaxBlock = 256 << 20;
    const ushort FlagCompressed = 1;
    enum BlockType : ushort { Info = 1, Columns, Rows, Names, Stacks, Modules, LuaRows, LuaSecond, SlowFrame, Event, GpuPasses, End, Sources, Moments, GameThread }

    public static SessionFile Read(string path)
    {
        // the game may still be writing it
        using var stream = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        var all = new byte[stream.Length];
        int length = stream.ReadAtLeast(all, all.Length, throwOnEndOfStream: false);
        return Read(all.AsSpan(0, length), path);
    }

    public static SessionFile Read(ReadOnlySpan<byte> file, string path)
    {
        if (file.Length < FileHeaderSize || BinaryPrimitives.ReadUInt32LittleEndian(file) != FileMagic) throw new InvalidDataException($"{path} is not a session file");
        uint version = BinaryPrimitives.ReadUInt32LittleEndian(file[4..]);
        if (version != Version) throw new InvalidDataException($"{path} has format version {version}; this gthruster64.exe reads version {Version}");
        var s = new SessionFile { Path = path, StartedUtc = DateTime.FromFileTimeUtc(BinaryPrimitives.ReadInt64LittleEndian(file[8..])) };
        using var unpacker = new Unpacker();
        for (int at = FileHeaderSize; at + BlockHeaderSize <= file.Length;)
        {
            var h = file.Slice(at, BlockHeaderSize);
            uint stored = BinaryPrimitives.ReadUInt32LittleEndian(h[8..]), plain = BinaryPrimitives.ReadUInt32LittleEndian(h[12..]);
            at += BlockHeaderSize;
            if (BinaryPrimitives.ReadUInt32LittleEndian(h) != BlockMagic || stored > file.Length - at || plain > MaxBlock) break;
            var payload = file.Slice(at, (int)stored);
            if (Checksum(payload) != BinaryPrimitives.ReadUInt32LittleEndian(h[16..])) break;
            at += (int)stored;
            bool packed = (BinaryPrimitives.ReadUInt16LittleEndian(h[6..]) & FlagCompressed) != 0;
            s.Take((BlockType)BinaryPrimitives.ReadUInt16LittleEndian(h[4..]), packed ? unpacker.Unpack(payload, (int)plain) : payload);
        }
        return s;
    }

    static uint Checksum(ReadOnlySpan<byte> data)
    {
        uint h = 2166136261;
        foreach (byte b in data) h = (h ^ b) * 16777619;
        return h;
    }

    void Take(BlockType type, ReadOnlySpan<byte> payload)
    {
        var p = new Cursor(payload);
        switch (type)
        {
            case BlockType.Info:
                foreach (var line in Encoding.UTF8.GetString(payload).Split('\n'))
                    if (line.IndexOf('=') is int eq and > 0) Info[line[..eq]] = line[(eq + 1)..].Trim();
                break;
            case BlockType.Columns:
            {
                var table = TableOf(p.U8());
                for (int n = p.U16(); n > 0; n--) { var name = p.Text(); p.U8(); table?.AddColumn(name); }
                break;
            }
            case BlockType.Rows:
            {
                var table = TableOf(p.U8());
                int rows = (int)p.U32();
                table?.AddRows(p.Rest, rows);
                break;
            }
            case BlockType.Names:
                while (!p.AtEnd) names[p.U32()] = p.Text();
                break;
            case BlockType.Stacks:
                while (!p.AtEnd)
                {
                    uint id = p.U32();
                    var addresses = new ulong[p.U8()];
                    for (int i = 0; i < addresses.Length; i++) addresses[i] = p.U64();
                    Stacks[id] = addresses;
                }
                break;
            case BlockType.Modules:
            {
                var list = new List<Module>();
                while (!p.AtEnd) list.Add(new Module(p.U64(), p.U32(), p.U32(), p.Text()));
                ModuleLists.Add(list);
                break;
            }
            case BlockType.LuaRows:
                while (!p.AtEnd)
                {
                    uint id = p.U32();
                    byte kind = p.U8(), realm = p.U8();
                    bool counted = p.U8() != 0;
                    LuaRows[id] = new LuaRow(kind, realm, counted, Name(p.U32()), Name(p.U32()), (int)p.U32());
                }
                break;
            case BlockType.LuaSecond:
            {
                uint time = p.U32();
                LuaSeconds.Add(new LuaSecond(time, ReadLua(ref p, (int)p.U32())));
                break;
            }
            case BlockType.SlowFrame: SlowFrames.Add(ReadSlowFrame(ref p)); break;
            case BlockType.Event: Events.Add(new Event(p.U32(), (EventKind)p.U8(), p.Text())); break;
            case BlockType.GpuPasses:
            {
                uint time = p.U32(), frames = p.U32();
                var passes = new List<(string, double)>();
                for (int n = p.U16(); n > 0; n--) passes.Add((Name(p.U32()), p.U32() / TimeUnitsPerMs));
                Gpu.Add(new GpuPasses(time, frames, passes));
                break;
            }
            case BlockType.End: Ended = true; break;
            case BlockType.Sources:
                p.U32();
                for (int n = p.U8(); n > 0; n--)
                {
                    var name = p.Text();
                    Sources[name] = new Source(p.Text(), (SourceState)p.U8(), p.U32(), p.Text());
                }
                break;
            case BlockType.Moments:
                while (!p.AtEnd) Moments.Add(new Moment(p.U32(), p.U8(), Name(p.U32()), p.U32()));
                break;
            case BlockType.GameThread:
            {
                uint number = p.U32();
                GameThreads[number] = new GameThread((int)p.U32(), p.U32() / TimeUnitsPerMs, p.U32() / TimeUnitsPerMs, p.U32() / TimeUnitsPerMs, p.U32() / TimeUnitsPerMs);
                break;
            }
        }
    }

    Table TableOf(byte table) => table switch { 1 => Frames, 2 => Presents, 3 => Seconds, _ => null };
    string Name(uint id) => names.GetValueOrDefault(id, "");

    static List<(uint, LuaCells)> ReadLua(ref Cursor p, int count)
    {
        var rows = new List<(uint, LuaCells)>();
        for (; count > 0; count--) rows.Add((p.U32(), new LuaCells(p.U32(), Time(p.U32()), Time(p.U32()), p.U32(), Time(p.U32()), p.U32(), p.U32())));
        return rows;
        // Recordings made before 0.2.80 have the largest number where a time came out a little below zero.
        static uint Time(uint units) => units == uint.MaxValue ? 0 : units;
    }

    SlowFrame ReadSlowFrame(ref Cursor p)
    {
        uint number = p.U32();
        double ms = p.U32() / TimeUnitsPerMs, suspended = p.U32() / TimeUnitsPerMs;
        bool whole = p.U8() != 0;
        int scopeCount = p.U16(), threadCount = p.U16(), luaCount = p.U16();
        var scopes = new List<Scope>();
        for (int i = 0; i < scopeCount; i++) scopes.Add(new Scope((short)p.U16(), p.U8(), Name(p.U32()), p.U32(), p.U32() / TimeUnitsPerMs));
        var threads = new List<ThreadStacks>();
        for (int i = 0; i < threadCount; i++)
        {
            byte kind = p.U8();
            int samples = p.U16();
            var stacks = new List<(uint, int)>();
            for (int n = p.U16(); n > 0; n--) stacks.Add((p.U32(), p.U16()));
            threads.Add(new ThreadStacks(kind, samples, stacks));
        }
        return new SlowFrame(number, ms, suspended, whole, scopes, threads, ReadLua(ref p, luaCount));
    }

    /// <summary>A payload read from front to back; reading past its end throws.</summary>
    ref struct Cursor
    {
        ReadOnlySpan<byte> rest;
        public Cursor(ReadOnlySpan<byte> payload) => rest = payload;
        public readonly bool AtEnd => rest.IsEmpty;
        public readonly ReadOnlySpan<byte> Rest => rest;
        ReadOnlySpan<byte> Next(int bytes) { var taken = rest[..bytes]; rest = rest[bytes..]; return taken; }
        public byte U8() => Next(1)[0];
        public ushort U16() => BinaryPrimitives.ReadUInt16LittleEndian(Next(2));
        public uint U32() => BinaryPrimitives.ReadUInt32LittleEndian(Next(4));
        public ulong U64() => BinaryPrimitives.ReadUInt64LittleEndian(Next(8));
        public string Text() => Encoding.UTF8.GetString(Next(U16()));
    }

    /// <summary>The Windows Compression API: raw blocks of XPRESS with Huffman.</summary>
    sealed class Unpacker : IDisposable
    {
        const uint XpressHuffRaw = 4 | (1 << 29);
        readonly IntPtr handle;
        public Unpacker()
        {
            if (!CreateDecompressor(XpressHuffRaw, IntPtr.Zero, out handle)) throw new InvalidOperationException($"CreateDecompressor failed ({Marshal.GetLastWin32Error()})");
        }
        public byte[] Unpack(ReadOnlySpan<byte> packed, int length)
        {
            var plain = new byte[length];
            if (!Decompress(handle, packed.ToArray(), (nuint)packed.Length, plain, (nuint)length, out nuint got) || (int)got != length)
                throw new InvalidDataException("a block does not unpack");
            return plain;
        }
        public void Dispose() => CloseDecompressor(handle);

        [DllImport("cabinet.dll", SetLastError = true)] static extern bool CreateDecompressor(uint algorithm, IntPtr allocation, out IntPtr handle);
        [DllImport("cabinet.dll", SetLastError = true)] static extern bool Decompress(IntPtr handle, byte[] packed, nuint packedSize, byte[] plain, nuint plainSize, out nuint got);
        [DllImport("cabinet.dll")] static extern bool CloseDecompressor(IntPtr handle);
    }
}
