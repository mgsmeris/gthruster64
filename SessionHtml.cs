using System.Globalization;
using System.Net;
using System.Text;

namespace GThruster64;

/// <summary>The session report as one HTML file: no script, style or picture from elsewhere.</summary>
static class SessionHtml
{
    const string Style = """
:root { color-scheme: light; --surface-0:#f6f6f4; --surface-1:#fff; --border:#e2e2de; --grid:#ececea; --text-primary:#191919; --text-secondary:#5f5f5b;
  --series-1:#257de0; --series-2:#f47230; --series-3:#00b894; --series-4:#f2a600; --series-5:#ee7fac; --series-other:#a8a8a4; }
@media (prefers-color-scheme: dark) { :root { color-scheme: dark; --surface-0:#121212; --surface-1:#191919; --border:#2e2e2c; --grid:#262624; --text-primary:#efefef;
  --text-secondary:#9c9c9c; --series-1:#338ced; --series-2:#e76624; --series-3:#00a888; --series-4:#d28e05; --series-5:#e24d8b; --series-other:#5c5c5a; } }
* { box-sizing: border-box; }
body { margin: 0; background: var(--surface-0); color: var(--text-primary); font: 14px/1.45 "Segoe UI", system-ui, sans-serif; }
main { max-width: 1200px; margin: 0 auto; padding: 24px 28px 64px; }
h1 { font-size: 20px; margin: 0 0 4px; font-weight: 600; } h2 { font-size: 15px; margin: 0 0 10px; font-weight: 600; }
.meta, .hint { color: var(--text-secondary); font-size: 13px; } .hint { margin: 0 0 10px; }
.panel { background: var(--surface-1); border: 1px solid var(--border); border-radius: 8px; padding: 16px 18px; margin: 16px 0; overflow-x: auto; }
.tiles { display: grid; grid-template-columns: repeat(auto-fit, minmax(120px, 1fr)); gap: 12px; margin-top: 16px; }
.tile { background: var(--surface-1); border: 1px solid var(--border); border-radius: 8px; padding: 12px 14px; }
.tile .v { font-size: 22px; font-weight: 600; } .tile .l { color: var(--text-secondary); font-size: 12.5px; }
table { border-collapse: collapse; width: 100%; } th { text-align: left; font-weight: 600; font-size: 12.5px; color: var(--text-secondary); }
th, td { padding: 4px 10px 4px 0; border-bottom: 1px solid var(--grid); vertical-align: top; } .n { text-align: right; font-variant-numeric: tabular-nums; white-space: nowrap; }
td.bars { width: 34%; min-width: 180px; } .bar { height: 7px; border-radius: 0 4px 4px 0; margin: 2px 0; min-width: 1px; }
.share { display: flex; gap: 2px; height: 22px; margin-bottom: 10px; } .share i { display: block; min-width: 2px; } .share i:first-child { border-radius: 4px 0 0 4px; } .share i:last-child { border-radius: 0 4px 4px 0; }
.legend { display: flex; flex-wrap: wrap; gap: 6px 16px; margin-bottom: 8px; font-size: 12.5px; } .legend span { display: inline-flex; align-items: center; gap: 6px; }
.sw { width: 11px; height: 11px; border-radius: 3px; flex: none; }
details { margin: 4px 0; } summary { cursor: pointer; } code { font: 12.5px Consolas, monospace; white-space: pre; }
svg { display: block; width: 100%; height: auto; } svg text { fill: var(--text-secondary); font-size: 11px; } .wrap { position: relative; }
.tip { position: absolute; top: 4px; pointer-events: none; display: none; background: var(--surface-1); border: 1px solid var(--border); border-radius: 6px; padding: 6px 9px; font-size: 12.5px; white-space: pre; }
""";
    // The moment under the pointer, from the figures in data-points.
    const string Script = """
for (const w of document.querySelectorAll('.wrap')) {
  const svg = w.querySelector('svg'), tip = w.querySelector('.tip'), line = w.querySelector('.cross'), points = JSON.parse(svg.dataset.points), box = svg.viewBox.baseVal;
  const left = +svg.dataset.left, right = +svg.dataset.right;
  svg.addEventListener('pointermove', e => {
    const r = svg.getBoundingClientRect(), x = (e.clientX - r.left) / r.width * box.width;
    const p = points[Math.max(0, Math.min(points.length - 1, Math.floor((x - left) / (right - left) * points.length)))];
    line.setAttribute('x1', p.x); line.setAttribute('x2', p.x); line.style.display = '';
    tip.textContent = p.t; tip.style.display = 'block';
    tip.style.left = Math.min(r.width - tip.offsetWidth, p.x / box.width * r.width + 10) + 'px';
  });
  svg.addEventListener('pointerleave', () => { tip.style.display = 'none'; line.style.display = 'none'; });
}
""";

    static readonly string[] LimitColors = { "--series-1", "--series-2", "--series-3", "--series-4", "--series-5", "--series-other" };
    static string E(string s) => WebUtility.HtmlEncode(s);
    static string F(double v, string format = "F2") => v.ToString(format, CultureInfo.InvariantCulture);
    static string Clock(double seconds) => $"{(int)(seconds / 60)}:{(int)(seconds % 60):00}";
    static string Name(SessionAnalysis a) => System.IO.Path.GetFileNameWithoutExtension(a.File.Path);

    static string Document(string title, StringBuilder body) =>
        $"<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\"><title>{E(title)}</title>\n<style>{Style}</style></head>\n<body><main>{body}</main><script>{Script}</script></body></html>\n";
    static void Panel(StringBuilder b, string title, string hint, Action content)
    {
        b.Append($"<section class=\"panel\"><h2>{E(title)}</h2>");
        if (hint.Length > 0) b.Append($"<p class=\"hint\">{E(hint)}</p>");
        content();
        b.Append("</section>\n");
    }
    static void Tile(StringBuilder b, string value, string label) => b.Append($"<div class=\"tile\"><div class=\"v\">{E(value)}</div><div class=\"l\">{E(label)}</div></div>");
    static string Legend(params (string Color, string Label)[] items) =>
        "<div class=\"legend\">" + string.Concat(items.Select(i => $"<span><i class=\"sw\" style=\"background:var({i.Color})\"></i>{E(i.Label)}</span>")) + "</div>";
    static string Bars(double most, params (double Value, string Color)[] bars) =>
        "<td class=\"bars\">" + string.Concat(bars.Select(x => $"<div class=\"bar\" title=\"{F(x.Value)} ms\" style=\"width:{F(100 * x.Value / Math.Max(1e-9, most))}%;background:var({x.Color})\"></div>")) + "</td>";

    public static string Page(SessionAnalysis a)
    {
        var b = new StringBuilder();
        var info = a.File.Info;
        b.Append($"<h1>{E(info.GetValueOrDefault("map", "?"))}</h1><div class=\"meta\">{E(Name(a))} · gThruster64 {E(info.GetValueOrDefault("version", "?"))} · {E(info.GetValueOrDefault("cpu", ""))}")
         .Append($"<br>{F(a.Seconds / 60, "F1")} minutes: play {F(a.PlaySeconds / 60, "F1")}, loading {F(a.LoadingSeconds / 60, "F1")}, menu open {F(a.MenuSeconds / 60, "F1")}, window not in focus {F(a.UnfocusedSeconds / 60, "F1")}. Every figure below is of play only.");
        if (!a.File.Ended) b.Append("<br>The file was cut off: the game ended without closing it. All up to the last seconds is here.");
        if (a.PartLine() is string part) b.Append($"<br>{E(part)}.");
        b.Append("</div>");
        if (a.MissingLines() is { Count: > 0 } missing)
            Panel(b, "Missing or empty in this recording", "What was not recorded is no zero: the figures below say so where they need it.", () =>
                b.Append("<ul>").Append(string.Concat(missing.Select(m => $"<li>{E(m.Replace("  ", ": "))}</li>"))).Append("</ul>"));
        if (a.Play.Count == 0) return Document(Name(a), b.Append("<p>No frames of play were recorded.</p>"));

        b.Append("<div class=\"tiles\">");
        Tile(b, F(1000 / a.Average, "F0"), "fps on average"); Tile(b, F(a.Low1, "F0"), "1 % low, fps"); Tile(b, F(a.Low01, "F0"), "0.1 % low, fps");
        Tile(b, F(a.Average), "average ms"); Tile(b, F(a.Median), "median ms"); Tile(b, F(a.P95), "p95 ms"); Tile(b, F(a.P99), "p99 ms"); Tile(b, F(a.P999), "p99.9 ms"); Tile(b, F(a.Worst, "F1"), "worst ms");
        b.Append("</div>");
        if (a.GeneratedLine() is string generated)
            Panel(b, "Generated frames", "Every other figure on this page is of the game's own frames.", () => b.Append($"<p>{E(generated)} {E(SessionAnalysis.GeneratedNote)}</p>"));

        Panel(b, "What limited the frames", "Told from the waits: the thread that waits is not the one that limits.", () => Limits(b, a));
        Panel(b, "What would help most", "Milliseconds per frame that could be gained at most, if the part were gone altogether and until the next part limits. The parts overlap; do not add them up.", () =>
        {
            b.Append("<table><tr><th>Part</th><th class=\"n\">usual frame, ms</th><th class=\"n\">slowest 1 %, ms</th><th>how sure</th><th>why</th></tr>");
            foreach (var x in a.Advices.Take(25))
                b.Append($"<tr><td>{E(x.Name)}</td><td class=\"n\">{F(x.GainMs)}</td><td class=\"n\">{F(x.SlowGainMs)}</td><td>{x.Sure}</td><td>{E(x.Why)}</td></tr>");
            b.Append("</table>");
        });
        Panel(b, "Over time", "", () => OverTime(b, a));
        Panel(b, "Where the game thread's time goes", "Milliseconds per frame. Each scope's own time counts for one stage, so the stages add up to the frame.", () =>
        {
            b.Append(Legend(("--series-1", "all frames"), ("--series-2", "slowest 1 %")));
            StageTable(b, SessionAnalysis.Stages.Select(s => (s.Label, a.MeanMs(s.Column, a.Play), a.MeanMs(s.Column, a.Slowest))), "all frames", "slowest 1 %");
        });
        Panel(b, $"Time no scope names: {F(a.UnnamedShare(a.Play) * 100, "F1")} % of the frame, {F(a.UnnamedShare(a.Slowest) * 100, "F1")} % of the slowest 1 %",
            $"About twenty times a second the game thread's stack is taken. In {a.UnnamedMoments} of {a.KnownMoments} moments of play no scope was open; it was in these functions then.", () =>
        {
            const int MostPlaces = 25;
            b.Append("<table>");
            foreach (var (name, share) in a.UnnamedPlaces.Take(MostPlaces)) b.Append($"<tr><td>{E(name)}</td><td class=\"n\">{F(share * 100, "F1")} %</td></tr>");
            b.Append("</table>");
        });
        Panel(b, "The rest of a frame", "Averages per frame.", () => Counts(b, a));
        Panel(b, $"Slow frames: {a.SlowFrames.Count}", "Frames over twice the running median and over 8 ms, by what took the extra time. The worst are kept with their scopes, stacks and Lua rows.", () => SlowFrames(b, a));
        if (a.Lua.Count > 0) Panel(b, "Lua", "Own time without what it calls. Rows of different kinds overlap: a hook contains the functions that ran in it. Sampled rows have no exact call count; of very short calls only a part is timed and the rest count as the average of those." + a.LuaTimesNote, () => LuaTables(b, a));
        if (a.GpuPasses.Count > 0) Panel(b, "Graphics card, by pass", "Milliseconds per frame.", () =>
        {
            b.Append("<table>");
            foreach (var (name, ms) in a.GpuPasses) b.Append($"<tr><td>{E(name)}</td><td class=\"n\">{F(ms)}</td>{Bars(a.GpuPasses[0].Ms, (ms, "--series-1"))}</tr>");
            b.Append("</table>");
        });
        if (a.Markers.Count > 0) Panel(b, "Markers (F9)", "The five seconds before each.", () => Markers(b, a));
        Panel(b, "Session", "", () =>
        {
            b.Append($"<p class=\"hint\">Recording cost {E(a.OverheadLine())}; {F(double.TryParse(info.GetValueOrDefault("scope_ns"), out var ns) ? ns : 0, "F1")} ns per scope.");
            if (a.StopsMeasured) b.Append($" For its stacks the game thread was stopped {a.GameStops} times, {F(a.GameStoppedMs, "F1")} ms in all, {F(a.GameLongestStopMs * 1000, "F0")} us at the longest.");
            b.Append("</p>");
            b.Append("<details><summary>Options in use</summary><table>");
            foreach (var (k, v) in info.OrderBy(k => k.Key, StringComparer.Ordinal)) b.Append($"<tr><td>{E(k)}</td><td>{E(v)}</td></tr>");
            b.Append("</table></details>");
        });
        return Document(Name(a), b);
    }

    /// <summary>A figure, or that its source gave none.</summary>
    static string Of(SessionAnalysis a, string source, double value) => a.Missing(source) ? "not recorded" : F(value);

    static void Limits(StringBuilder b, SessionAnalysis a)
    {
        var shown = Enumerable.Range(0, a.LimitShare.Length).Where(i => a.LimitShare[i] > 0).ToArray();
        b.Append("<div class=\"share\">");
        foreach (int i in shown) b.Append($"<i title=\"{SessionAnalysis.LimitNames[i]}: {F(a.LimitShare[i] * 100, "F1")} %\" style=\"flex:{F(a.LimitShare[i], "F4")};background:var({LimitColors[i]})\"></i>");
        b.Append("</div>").Append(Legend(shown.Select(i => (LimitColors[i], $"{SessionAnalysis.LimitNames[i]} {F(a.LimitShare[i] * 100, "F1")} %")).ToArray()));
        b.Append("<table><tr><th>ms per frame</th><th class=\"n\">all frames</th><th class=\"n\">slowest 1 %</th></tr>");
        void Row(string name, Func<SessionAnalysis.Frame, double> value, string source = "") =>
            b.Append($"<tr><td>{name}</td><td class=\"n\">{Of(a, source, a.Play.Average(value))}</td><td class=\"n\">{Of(a, source, a.Slowest.Average(value))}</td></tr>");
        Row("frame", x => x.Ms); Row("game thread's work", a.GameMs); Row("render thread's work", x => x.RenderMs, "presents"); Row("graphics card", x => x.GpuMs, "gpu_time");
        b.Append("</table>");
    }

    static void StageTable(StringBuilder b, IEnumerable<(string Label, double A, double B)> rows, string nameA, string nameB)
    {
        var shown = rows.Where(r => r.A >= 0.005 || r.B >= 0.005).OrderByDescending(r => r.A).ToList();
        double most = shown.Count == 0 ? 1 : shown.Max(r => Math.Max(r.A, r.B));
        b.Append($"<table><tr><th>Stage</th><th class=\"n\">{E(nameA)}</th><th class=\"n\">{E(nameB)}</th><th></th></tr>");
        foreach (var (label, x, y) in shown) b.Append($"<tr><td>{E(label)}</td><td class=\"n\">{F(x)}</td><td class=\"n\">{F(y)}</td>{Bars(most, (x, "--series-1"), (y, "--series-2"))}</tr>");
        b.Append("</table>");
    }

    static void OverTime(StringBuilder b, SessionAnalysis a)
    {
        const int Width = 1100, Height = 260, Left = 40, Right = 1090, Top = 10, Bottom = 236, MostPoints = 260;
        double length = Math.Max(1, a.All[^1].EndS);
        int count = (int)Math.Clamp(Math.Ceiling(length), 1, MostPoints);
        var buckets = new List<double>[count];
        foreach (var x in a.Play) (buckets[Math.Min(count - 1, (int)(x.EndS / length * count))] ??= new()).Add(x.Ms);
        var second = a.File.Seconds;
        var points = Enumerable.Range(0, count).Select(i =>
        {
            var sorted = buckets[i]?.Order().ToArray();
            return (X: Left + (i + 0.5) / count * (Right - Left), At: (i + 0.5) / count * length, Has: sorted != null,
                Median: sorted == null ? 0 : SessionAnalysis.Percentile(sorted, 0.5), P99: sorted == null ? 0 : SessionAnalysis.Percentile(sorted, 0.99));
        }).ToArray();
        // the scale leaves single extreme moments cut off at the top instead of flattening everything else
        double top = Nice(Math.Max(1, SessionAnalysis.Percentile(points.Where(p => p.Has).Select(p => p.P99).Order().ToArray(), 0.98) * 1.15));
        double Y(double ms) => Bottom - Math.Min(1, ms / top) * (Bottom - Top);

        var data = new StringBuilder("[");
        int row = 0;
        foreach (var p in points)
        {
            while (row + 1 < second.Rows && second["time", row + 1] / SessionFile.MomentsPerSecond <= p.At) row++;
            string text = $"{Clock(p.At)}\n" + (p.Has ? $"median {F(p.Median)} ms\np99 {F(p.P99)} ms" : "no play");
            if (second.Rows > 0) text += $"\n{second["players", row]} players, {second["entities", row]} entities, ping {second["ping_ms", row]} ms";
            data.Append(data.Length > 1 ? "," : "").Append($"{{\"x\":{F(p.X, "F1")},\"t\":{System.Text.Json.JsonSerializer.Serialize(text)}}}");
        }
        data.Append(']');

        b.Append(Legend(("--series-1", "median frame time, ms"), ("--series-2", "p99 frame time, ms")));
        b.Append($"<div class=\"wrap\"><svg viewBox=\"0 0 {Width} {Height}\" role=\"img\" aria-label=\"Frame time over the session\" data-left=\"{Left}\" data-right=\"{Right}\" data-points=\"{E(data.ToString())}\">");
        for (int i = 0; i <= 4; i++)
            b.Append($"<line x1=\"{Left}\" x2=\"{Right}\" y1=\"{F(Y(top * i / 4))}\" y2=\"{F(Y(top * i / 4))}\" stroke=\"var(--grid)\"/><text x=\"{Left - 6}\" y=\"{F(Y(top * i / 4) + 4)}\" text-anchor=\"end\">{F(top * i / 4, "0.#")}</text>");
        for (int i = 0; i <= 6; i++) b.Append($"<text x=\"{F(Left + (Right - Left) * i / 6.0)}\" y=\"{Height - 6}\" text-anchor=\"{(i == 0 ? "start" : i == 6 ? "end" : "middle")}\">{Clock(length * i / 6)}</text>");
        foreach (var m in a.Markers)
        {
            double x = Left + m.AtS / length * (Right - Left);
            b.Append($"<line x1=\"{F(x)}\" x2=\"{F(x)}\" y1=\"{Top}\" y2=\"{Bottom}\" stroke=\"var(--text-secondary)\" stroke-dasharray=\"3 3\"/><text x=\"{F(x + 3)}\" y=\"{Top + 9}\">F9</text>");
        }
        foreach (var (color, value) in new (string, Func<int, double>)[] { ("--series-2", i => points[i].P99), ("--series-1", i => points[i].Median) })
        {
            var path = new StringBuilder();
            for (int i = 0; i < count; i++)
                if (points[i].Has) path.Append(i > 0 && points[i - 1].Has ? 'L' : 'M').Append($"{F(points[i].X, "F1")} {F(Y(value(i)), "F1")}");
            b.Append($"<path d=\"{path}\" fill=\"none\" stroke=\"var({color})\" stroke-width=\"2\" stroke-linejoin=\"round\" stroke-linecap=\"round\"/>");
        }
        b.Append($"<line class=\"cross\" style=\"display:none\" y1=\"{Top}\" y2=\"{Bottom}\" stroke=\"var(--text-secondary)\"/></svg><div class=\"tip\"></div></div>");

        // the same by minute, to read
        b.Append("<details><summary>By minute</summary><table><tr><th>minute</th><th class=\"n\">fps</th><th class=\"n\">median ms</th><th class=\"n\">p99 ms</th><th class=\"n\">worst ms</th><th class=\"n\">slow</th></tr>");
        var slow = a.SlowFrames.ToLookup(s => (int)(s.Frame.EndS / 60));
        foreach (var g in a.Play.GroupBy(x => (int)(x.EndS / 60)))
        {
            var sorted = g.Select(x => x.Ms).Order().ToArray();
            b.Append($"<tr><td>{g.Key}</td><td class=\"n\">{F(1000 / sorted.Average(), "F0")}</td><td class=\"n\">{F(SessionAnalysis.Percentile(sorted, 0.5))}</td><td class=\"n\">{F(SessionAnalysis.Percentile(sorted, 0.99))}</td><td class=\"n\">{F(sorted[^1], "F1")}</td><td class=\"n\">{slow[g.Key].Count()}</td></tr>");
        }
        b.Append("</table></details>");
    }
    static double Nice(double most)
    {
        double step = Math.Pow(10, Math.Floor(Math.Log10(most)));
        foreach (double m in new[] { 1, 1.2, 1.6, 2, 2.4, 3.2, 4, 6, 8 }) if (m * step >= most) return m * step;
        return 10 * step;
    }

    static readonly (string Label, string Column, double Scale, bool Present)[] CountRows =
    {
        ("Lua collector's steps, ms", "gc_step", SessionFile.TimeUnitsPerMs, false), ("Lua full collections, ms", "gc_full", SessionFile.TimeUnitsPerMs, false), ("allocated by Lua, KB", "lua_bytes", 1024, false),
        ("engine calls into Lua", "lua_calls", 1, false), ("models drawn", "models_drawn", 1, false), ("prop draws", "prop_draws", 1, false), ("particle draws", "particle_draws", 1, false), ("bone setups", "bone_setups", 1, false),
        ("file operations, game thread", "file_ops", 1, false), ("file time, game thread, ms", "file_time", SessionFile.TimeUnitsPerMs, false), ("received, bytes", "net_in", 1, false), ("sent, bytes", "net_out", 1, false),
        ("entities updated", "entity_updates", 1, false), ("draws", "draws", 1, true), ("passes", "passes", 1, true), ("draws skipped (shader not ready)", "skipped", 1, true), ("pipelines made", "pipelines_made", 1, true),
        ("pipelines made, ms", "pipelines", SessionFile.TimeUnitsPerMs, true), ("texture work, ms", "textures", SessionFile.TimeUnitsPerMs, true), ("uploads", "uploads", 1, true), ("uploaded, KB", "upload_bytes", 1024, true),
        ("render thread waits for the game, ms", "starved", SessionFile.TimeUnitsPerMs, true), ("render thread waits for the graphics card, ms", "gpu_wait", SessionFile.TimeUnitsPerMs, true), ("render thread waits for the display, ms", "swap_wait", SessionFile.TimeUnitsPerMs, true),
    };
    static void Counts(StringBuilder b, SessionAnalysis a)
    {
        b.Append("<table><tr><th></th><th class=\"n\">all frames</th><th class=\"n\">slowest 1 %</th></tr>");
        foreach (var (label, column, scale, present) in CountRows)
        {
            string Mean(List<SessionAnalysis.Frame> frames) =>
                Of(a, SessionAnalysis.SourceOf(column, present), (present ? a.PresentMean(column, frames) : a.Mean(column, frames)) / scale);
            b.Append($"<tr><td>{E(label)}</td><td class=\"n\">{Mean(a.Play)}</td><td class=\"n\">{Mean(a.Slowest)}</td></tr>");
        }
        b.Append("</table>");
    }

    static void SlowFrames(StringBuilder b, SessionAnalysis a)
    {
        const int MostCauses = 40, FramesOfACause = 5;
        b.Append("<table><tr><th>Cause</th><th class=\"n\">frames</th><th class=\"n\">extra ms in all</th><th class=\"n\">worst ms</th></tr>");
        foreach (var c in a.Causes.Take(MostCauses))
        {
            b.Append($"<tr><td><details><summary>{E(c.Name)}</summary>");
            foreach (var s in c.Frames.OrderByDescending(s => s.Data.Whole).ThenByDescending(s => s.Data.Ms).Take(FramesOfACause)) SlowFrameDetail(b, a, s);
            b.Append($"</details></td><td class=\"n\">{c.Count}</td><td class=\"n\">{F(c.ExtraMs, "F0")}</td><td class=\"n\">{F(c.WorstMs, "F1")}</td></tr>");
        }
        b.Append("</table>");
    }
    static void SlowFrameDetail(StringBuilder b, SessionAnalysis a, SessionAnalysis.Slow s)
    {
        const int StackDepth = 14, MostStacks = 3, MostLua = 12;
        string[] threads = { "game thread", "render thread", "draw worker" };
        var t = new StringBuilder();
        t.AppendLine($"{s.Data.Ms:F1} ms at {Clock(s.Frame.EndS)}, limited by the {SessionAnalysis.LimitNames[(int)s.Frame.Limit]}");
        var depth = new int[s.Data.Scopes.Count];
        for (int i = 0; i < depth.Length; i++)
        {
            var scope = s.Data.Scopes[i];
            depth[i] = scope.Parent >= 0 && scope.Parent < i ? depth[scope.Parent] + 1 : 0;
        }
        void Write(int parent)
        {
            for (int i = 0; i < depth.Length; i++)
            {
                if (s.Data.Scopes[i].Parent != parent) continue;
                t.AppendLine($"{s.Data.Scopes[i].Ms,8:F2}  {new string(' ', 2 * Math.Min(depth[i], 12))}{s.Data.Scopes[i].Name} x{s.Data.Scopes[i].Calls}");
                if (i > parent) Write(i);
            }
        }
        Write(-1);
        if (a.File.GameThreads.TryGetValue(s.Data.Number, out var game))
            t.AppendLine($"game thread: stopped {game.Stops} times for its stacks, {game.StoppedMs:F2} ms in all, {game.LongestStopMs:F3} ms at the longest; " +
                         $"of the {game.WatchedMs:F1} ms from its first stack to its last it had a processor for {game.RanMs:F1} ms");
        foreach (var thread in s.Data.Threads)
            foreach (var (stack, samples) in thread.Stacks.OrderByDescending(x => x.Samples).Take(MostStacks))
            {
                t.AppendLine($"{threads.ElementAtOrDefault(thread.Kind) ?? "thread"}, {samples} of {thread.Samples} samples:");
                foreach (var address in a.File.Stacks.GetValueOrDefault(stack, Array.Empty<ulong>()).Take(StackDepth)) t.AppendLine("          " + a.AddressName(address));
            }
        if (s.Data.Lua.Count > 0)
        {
            t.AppendLine("Lua, own time:");
            foreach (var (row, cells) in s.Data.Lua.Take(MostLua))
                if (a.File.LuaRows.TryGetValue(row, out var r)) t.AppendLine($"{cells.Exclusive / SessionFile.TimeUnitsPerMs,8:F2}  {SessionAnalysis.LuaName(r)}{(r.Counted && cells.Calls > 0 ? $" x{cells.Calls}" : "")}");
        }
        b.Append($"<code>{E(t.ToString())}</code>");
    }

    static void LuaTables(StringBuilder b, SessionAnalysis a)
    {
        const int MostRows = 25;
        foreach (var kind in a.Lua.GroupBy(l => l.Row.Kind).OrderBy(g => g.Key))
        {
            b.Append($"<details{(kind.Key is 0 or 8 ? " open" : "")}><summary>{E(SessionAnalysis.LuaKinds.ElementAtOrDefault(kind.Key) ?? "other")}: {F(kind.Sum(l => l.SelfMs) / a.Play.Count, "F3")} ms per frame</summary>")
             .Append("<table><tr><th></th><th class=\"n\">own ms per frame</th><th class=\"n\">with what it calls</th><th class=\"n\">calls</th><th class=\"n\">worst ms</th><th class=\"n\">in the interpreter</th><th class=\"n\">allocated, MB</th></tr>");
            foreach (var l in kind.Take(MostRows))
                b.Append($"<tr><td>{E(SessionAnalysis.LuaName(l.Row))}</td><td class=\"n\">{F(l.SelfMs / a.Play.Count, "F3")}</td><td class=\"n\">{F(l.WithMs / a.Play.Count, "F3")}</td>")
                 .Append(l.Row.Counted ? $"<td class=\"n\">{l.Calls}</td><td class=\"n\">{F(l.WorstMs)}</td>" : "<td class=\"n\">sampled</td><td></td>")
                 .Append(l.InterpretedMs > 0 ? $"<td class=\"n\">{F(100 * l.InterpretedMs / Math.Max(1e-9, l.SelfMs), "F0")} %</td>" : "<td></td>").Append($"<td class=\"n\">{F(l.Bytes / 1048576.0, "F1")}</td></tr>");
            b.Append("</table></details>");
        }
    }

    static void Markers(StringBuilder b, SessionAnalysis a)
    {
        b.Append("<table><tr><th>at</th><th class=\"n\">median ms</th><th class=\"n\">worst ms</th><th>slow frames in them</th></tr>");
        foreach (var m in a.Markers)
        {
            var sorted = m.Before.Select(x => x.Ms).Order().ToArray();
            var slow = a.SlowFrames.Where(s => m.Before.Contains(s.Frame)).ToList();
            b.Append($"<tr><td>{Clock(m.AtS)}</td><td class=\"n\">{F(SessionAnalysis.Percentile(sorted, 0.5))}</td><td class=\"n\">{F(sorted.LastOrDefault(), "F1")}</td><td>");
            if (slow.Count == 0) b.Append("none; the stages that rose most over the session: ").Append(E(Risen(a, m.Before)));
            foreach (var s in slow) { b.Append($"<details><summary>{F(s.Data.Ms, "F1")} ms, {E(s.Cause)}</summary>"); SlowFrameDetail(b, a, s); b.Append("</details>"); }
            b.Append("</td></tr>");
        }
        b.Append("</table>");
    }
    static string Risen(SessionAnalysis a, List<SessionAnalysis.Frame> of) => string.Join(", ", SessionAnalysis.Stages.Select(s => (s.Label, Ms: a.MeanMs(s.Column, of) - a.MeanMs(s.Column, a.Play)))
        .Where(x => x.Ms > 0.02).OrderByDescending(x => x.Ms).Take(3).Select(x => $"{x.Label} +{F(x.Ms)} ms").DefaultIfEmpty("no stage did"));

    public static string Compare(SessionAnalysis a, SessionAnalysis b)
    {
        var h = new StringBuilder();
        h.Append($"<h1>Comparison</h1><div class=\"meta\">A: {E(Name(a))}<br>B: {E(Name(b))}</div>");
        Panel(h, "Before reading the figures", "", () => h.Append("<ul>").Append(string.Concat(SessionReport.CompareNotes(a, b).Select(n => $"<li>{E(n)}</li>"))).Append("</ul>"));
        if (SessionReport.WhyNotComparable(a, b) is string why) return Document("Comparison", h.Append($"<p>{E(why)}</p>"));
        Panel(h, "Figures", "Differences under 3 % are left without a verdict: two visits to one server differ by that much.", () =>
        {
            h.Append("<table><tr><th></th><th class=\"n\">A</th><th class=\"n\">B</th><th class=\"n\">B - A</th><th></th></tr>");
            foreach (var (name, x, y, less) in SessionReport.CompareRows(a, b).Where(r => r.A >= 0.005 || r.B >= 0.005))
                h.Append($"<tr><td>{E(name)}</td><td class=\"n\">{F(x)}</td><td class=\"n\">{F(y)}</td><td class=\"n\">{F(y - x, "+0.00;-0.00;0.00")}</td><td>{SessionReport.Verdict(x, y, less)}</td></tr>");
            h.Append("</table>");
        });
        Panel(h, "Game thread by stage", "Milliseconds per frame of play.", () =>
        {
            h.Append(Legend(("--series-1", "A"), ("--series-2", "B")));
            StageTable(h, SessionAnalysis.Stages.Select(s => (s.Label, a.MeanMs(s.Column, a.Play), b.MeanMs(s.Column, b.Play))), "A", "B");
        });
        return Document("Comparison", h);
    }
}
