using System.Buffers.Binary;
using System.Text;

namespace GThruster64;

/// <summary>
/// gthruster64 selftest-session [known.g64s]: the reader and the report against made-up sessions with known answers and,
/// when given, the file the module's own test wrote (native/session/sessiontest.cpp). Ends with PASS or FAIL (exit code 0 / 1).
/// </summary>
static class SessionSelfTest
{
    static int fails;
    static void Check(bool ok, string what, string detail = "")
    {
        Console.WriteLine($"  {(ok ? "PASS" : "FAIL")}  {what}{(detail.Length > 0 ? ": " + detail : "")}");
        if (!ok) fails++;
    }
    static bool Near(double a, double b, double share = 0.01) => Math.Abs(a - b) <= Math.Max(1e-6, Math.Abs(b) * share);

    /// <summary>Writes the format of native/session/format.h, unpacked.</summary>
    sealed class Writer
    {
        readonly MemoryStream file = new();
        public Writer()
        {
            U32(file, 0x53343647); U32(file, 1);
            file.Write(BitConverter.GetBytes(DateTime.UtcNow.ToFileTimeUtc()));
        }
        public static void U16(Stream s, int v) { Span<byte> b = stackalloc byte[2]; BinaryPrimitives.WriteUInt16LittleEndian(b, (ushort)v); s.Write(b); }
        public static void U32(Stream s, uint v) { Span<byte> b = stackalloc byte[4]; BinaryPrimitives.WriteUInt32LittleEndian(b, v); s.Write(b); }
        public static void Text(Stream s, string t) { var b = Encoding.UTF8.GetBytes(t); U16(s, b.Length); s.Write(b); }
        public void Block(int type, Action<Stream> content)
        {
            var payload = new MemoryStream();
            content(payload);
            var bytes = payload.ToArray();
            uint sum = 2166136261;
            foreach (byte b in bytes) sum = (sum ^ b) * 16777619;
            U32(file, 0x42343647); U16(file, type); U16(file, 0); U32(file, (uint)bytes.Length); U32(file, (uint)bytes.Length); U32(file, sum);
            file.Write(bytes);
        }
        public void Table(byte table, string[] columns, List<uint[]> rows)
        {
            Block(2, s => { s.WriteByte(table); U16(s, columns.Length); foreach (var c in columns) { Text(s, c); s.WriteByte(0); } });
            Block(3, s =>
            {
                s.WriteByte(table); U32(s, (uint)rows.Count);
                for (int c = 0; c < columns.Length; c++)
                    for (int shift = 0; shift < 32; shift += 8)
                        foreach (var r in rows) s.WriteByte((byte)(r[c] >> shift));
            });
        }
        public byte[] Bytes => file.ToArray();
    }

    static uint T(double ms) => (uint)Math.Round(ms * SessionFile.TimeUnitsPerMs);

    /// <summary>Equal frames: what the game thread waits, and the render frame beside each.</summary>
    static SessionAnalysis Uniform(int frames, double ms, double waitRender, double limiter, double renderWait, double gpu, SessionFile.FrameFlags flags, double hooks = 0, double unnamed = 0, double starved = 0, double generationGpu = 0, (string Name, byte State, string Reason)[] sources = null)
    {
        var w = new Writer();
        w.Block(1, s => s.Write(Encoding.UTF8.GetBytes("map=gm_made_up\nversion=test\n")));
        var rows = new List<uint[]>();
        var presents = new List<uint[]>();
        double end = 0;
        for (uint i = 0; i < frames; i++)
        {
            end += ms;
            uint at = (uint)Math.Round(end * 100);
            rows.Add(new[] { i + 1, at, (uint)flags, T(ms), T(unnamed), T(waitRender), T(limiter), T(hooks) });
            var present = new List<uint> { at, i, i + 1, i + 1, T(gpu), T(ms), T(renderWait), T(starved), T(Math.Max(0, ms - renderWait - starved)) };
            if (generationGpu > 0) present.AddRange(new[] { 1u, T(generationGpu) });
            presents.Add(present.ToArray());
        }
        w.Table(1, new[] { "number", "end", "flags", "frame", "unnamed", "wait_render", "wait_limiter", "lua_hooks" }, rows);
        // without generated frames the table is the one of a recording from before there were any
        var columns = new List<string> { "end", "queue_frame", "number", "gpu_present", "gpu", "wall", "gpu_wait", "starved", "draw" };
        if (generationGpu > 0) columns.AddRange(new[] { "generated", "generation_gpu" });
        w.Table(2, columns.ToArray(), presents);
        if (sources != null) w.Block(13, s =>
        {
            Writer.U32(s, 0);
            s.WriteByte((byte)sources.Length);
            foreach (var x in sources) { Writer.Text(s, x.Name); Writer.Text(s, "label of " + x.Name); s.WriteByte(x.State); Writer.U32(s, x.State == 1 ? 9u : 0u); Writer.Text(s, x.Reason); }
        });
        w.Block(12, _ => { });
        return new SessionAnalysis(SessionFile.Read(w.Bytes, "made-up.g64s"));
    }
    static bool AllLimitedBy(SessionAnalysis a, SessionAnalysis.Limit limit) => a.LimitShare[(int)limit] > 0.99;

    public static int Run(string known)
    {
        fails = 0;
        const SessionFile.FrameFlags Usual = SessionFile.FrameFlags.LimiterSeen | SessionFile.FrameFlags.QueueKnown;
        var game = Uniform(1000, 10, waitRender: 0.1, limiter: 0, renderWait: 0, gpu: 4, Usual, hooks: 6);
        Check(AllLimitedBy(game, SessionAnalysis.Limit.GameThread), "no waits: the game thread limits");
        Check(AllLimitedBy(Uniform(1000, 10, 3, 0, 0.2, 5, Usual), SessionAnalysis.Limit.RenderThread), "the game waits for a render thread that never waits: the render thread limits");
        Check(AllLimitedBy(Uniform(1000, 10, 1, 0, 0.2, 3, Usual, starved: 6), SessionAnalysis.Limit.GameThread), "the render thread waits for the game longer than the game for it: the game thread limits");
        Check(AllLimitedBy(Uniform(1000, 10, 3, 0, 0.2, 5, Usual, starved: 1), SessionAnalysis.Limit.RenderThread), "a render thread that waits a little still limits");
        Check(AllLimitedBy(Uniform(1000, 10, 3, 0, 4, 9.5, Usual), SessionAnalysis.Limit.Gpu), "the render thread waits for a busy graphics card: the graphics card limits");
        Check(AllLimitedBy(Uniform(1000, 10, 3, 0, 6, 3, Usual), SessionAnalysis.Limit.Present), "the render thread waits, the graphics card is idle: the display limits");
        Check(AllLimitedBy(Uniform(1000, 10, 0.1, 5, 6, 3, Usual), SessionAnalysis.Limit.Limiter), "the frame limiter's wait is the longest: the limiter limits");
        Check(AllLimitedBy(Uniform(1000, 10, 3, 0, 4, 9.5, Usual | SessionFile.FrameFlags.NoStages), SessionAnalysis.Limit.Unknown), "without stages nothing is claimed");
        Check(AllLimitedBy(Uniform(1000, 10, 0, 0, 0, 3, SessionFile.FrameFlags.QueueKnown, unnamed: 8), SessionAnalysis.Limit.Unknown), "mostly unnamed time without the limiter's own scope: nothing is claimed");
        Check(AllLimitedBy(Uniform(1000, 10, 3, 0, 4, 9.5, Usual | SessionFile.FrameFlags.NoStages | SessionFile.FrameFlags.WaitsKnown), SessionAnalysis.Limit.Gpu),
            "without stages, but with the two waits measured apart, the limit is told");
        var partly = Uniform(1000, 10, 3, 0, 4, 0, Usual, sources: new[] { ("stages", (byte)1, ""), ("gpu_time", (byte)3, "no timestamps"), ("network", (byte)2, "a local game") });
        var partlyText = SessionReport.Text(partly);
        Check(partlyText.Contains("NOT RECORDED  label of gpu_time: no timestamps") && partlyText.Contains("nothing came  label of network: a local game") &&
            partlyText.IndexOf("NOT RECORDED") < partlyText.IndexOf("What limited"), "missing sources are at the top of the report, with the reason");
        Check(partlyText.Contains("no exact Lua times were taken"), "without Lua rows the recording's cost has no part for them");
        Check(SessionHtml.Page(partly).Contains("graphics card</td><td class=\"n\">not recorded"), "a missing figure is no zero on the page");
        Check(SessionReport.CompareNotes(game, partly).Any(n => n.StartsWith("B has no label of gpu_time")) && !SessionReport.CompareText(game, partly).Contains("graphics card, ms"),
            "nor in a comparison");
        var loading = Uniform(1000, 10, 0, 0, 0, 3, Usual | SessionFile.FrameFlags.Loading);
        Check(loading.Play.Count == 0 && Near(loading.LoadingSeconds, 10) && SessionReport.Text(loading).Contains("No frames of play"), "loading is not play");
        Check(Near(game.Average, 10) && Near(game.Low1, 100) && Near(game.PlaySeconds, 10), "average, lows and time");
        Check(!game.Advices.Any(x => x.Name == "Lua hooks and timers"), "the render thread works as long as the game thread: less Lua gains nothing and is not advised");
        // the same game with a render thread that is done after 4 ms
        var free = Uniform(1000, 10, 0.1, 0, 6, 4, Usual, hooks: 7);
        Check(free.Advices.Count > 0 && free.Advices[0].Name == "Lua hooks and timers" && Near(free.Advices[0].GainMs, 5.9, 0.02), "a gain ends where the next part limits",
            free.Advices.Count > 0 ? $"{free.Advices[0].Name} {free.Advices[0].GainMs:F2} ms" : "");
        Check(!Uniform(1000, 10, 0, 6, 6, 3, Usual, hooks: 3).Advices.Any(x => x.GainMs > 0), "under the frame limiter nothing gains");
        var compared = SessionReport.CompareText(game, Uniform(1000, 5, 0.1, 0, 0, 4, Usual, hooks: 3));
        Check(compared.Split('\n').Any(l => l.Contains("average, ms") && l.Contains("better")), "a comparison says which is better");
        Check(SessionHtml.Compare(game, free).Contains("</html>"), "the comparison's page is written");

        CheckGenerated(game);
        if (known != null) CheckKnown(known);
        Console.WriteLine(fails == 0 ? "PASS" : $"FAIL ({fails})");
        return fails == 0 ? 0 : 1;
    }

    static void CheckGenerated(SessionAnalysis without)
    {
        const SessionFile.FrameFlags Usual = SessionFile.FrameFlags.LimiterSeen | SessionFile.FrameFlags.QueueKnown;
        const string Shown = "Game: 72 fps. Shown: 144 pictures per second, 72 of them generated.";
        // 72 frames a second of the game, held back for 4 of their 13.9 ms, with a picture generated after each
        var held = Uniform(1000, 1000.0 / 72, waitRender: 4, limiter: 0, renderWait: 0.2, gpu: 5, Usual, starved: 6, generationGpu: 1.5);
        var text = SessionReport.Text(held);
        Check(text.Contains(Shown) && text.Contains("do not make the game faster") && text.Contains("72 fps on average"), "generated pictures are named apart from the game's fps");
        Check(Near(held.Low1, 72) && Near(held.Average, 1000.0 / 72) && Near(held.GeneratedShare, 1, 0.002) && Near(held.GenerationMs, 1.5), "the lows and frame times stay those of the game");
        Check(Near(held.Play.Average(x => x.GpuMs), 6.5), "the graphics card's time has the generation in it", $"{held.Play.Average(x => x.GpuMs):F2} ms");
        Check(AllLimitedBy(held, SessionAnalysis.Limit.Limiter), "held back for the generated pictures: the limiter limits");
        Check(SessionHtml.Page(held).Contains(Shown), "the page says it too");
        Check(without.GeneratedLine() == null && !SessionReport.Text(without).Contains("enerated") && !SessionHtml.Page(without).Contains("Generated frames"), "a recording without the columns says nothing of it");
        foreach (var (a, b) in new[] { (held, without), (without, held) })
        {
            var compared = SessionReport.CompareText(a, b);
            Check(compared.Contains("Not compared") && !compared.Contains("average fps") && !SessionHtml.Compare(a, b).Contains("average fps"), "with and without generated frames is not compared, and why is said");
        }
        Check(SessionReport.CompareText(held, held).Contains("average fps"), "two recordings with them are compared");
    }

    /// <summary>The file of sessiontest.exe: 3000 frames of 4 ms, one of 40, with their stages.</summary>
    static void CheckKnown(string path)
    {
        var bytes = File.ReadAllBytes(path);
        var a = new SessionAnalysis(SessionFile.Read(bytes, path));
        Check(a.File.Ended && a.File.Frames.Rows == 3000 && a.Play.Count == 2999, "the module's file reads whole; the frame the map came up in is not play", $"{a.Play.Count} frames of play, ended {a.File.Ended}");
        Check(Near(a.Median, 4) && Near(a.Worst, 40), "its median and worst frame", $"{a.Median:F3}, {a.Worst:F1}");
        Check(Near(a.MeanMs("lua_hooks", a.Play), a.Average * 0.5), "its stages");
        double stages = SessionAnalysis.Stages.Sum(s => a.MeanMs(s.Column, a.Play));
        Check(Near(stages, a.Average), "the stages add up to the frame", $"{stages:F3} of {a.Average:F3} ms");
        Check(a.SlowFrames.Count == 1 && a.SlowFrames[0].Data.Scopes.Count == 3, "its slow frame and scopes", a.Causes.Count > 0 ? a.Causes[0].Name : "none");
        Check(a.File.Sources.Count > 10 && a.File.Sources["gpu_passes"].State == SessionFile.SourceState.Refused && a.Missing("gpu_passes") && !a.Missing("stages"), "its sources");
        Check(a.File.Presents.Has("generated") && Near(a.GeneratedShare, 0.5) && Near(a.GenerationMs, 1.2), "its generated pictures, one after every other frame", a.GeneratedLine() ?? "none");
        Check(a.Markers.Count == 6 && a.Markers.All(m => m.Before.Count > 0), "its markers", $"{a.Markers.Count}");
        Check(a.Lua.Any(l => l.Row.Name == "HUDPaint" && l.Row.Counted), "its Lua rows");
        var text = SessionReport.Text(a);
        Check(text.Split('\n').Length <= 81, "the text has at most 80 lines", $"{text.Split('\n').Length - 1}");
        Check(a.LuaOverheadShare is double lua && Near(lua, 0.025 * 0.5) && text.Contains("estimated for the exact Lua times"), "the recording's cost names the part of the exact Lua times", a.OverheadLine());
        Check(!text.Contains("STEAM_") && !SessionHtml.Page(a).Contains("76561198"), "no ids in the report");
        var cut = SessionFile.Read(bytes.AsSpan(0, bytes.Length * 6 / 10), path);
        Check(!cut.Ended && cut.Frames.Rows is > 0 and < 3000 && SessionReport.Text(new SessionAnalysis(cut)).Contains("cut off"), "cut off in the middle it reads up to there", $"{cut.Frames.Rows} frames");
        SessionReport.Write(path);
    }
}
