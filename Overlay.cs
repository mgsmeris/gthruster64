using System.Diagnostics;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace GThruster64;

/// <summary>
/// A separate, click-through, always-on-top window drawn over the game window.
/// Nothing is injected into the game. Needs the game in windowed or borderless
/// mode; exclusive fullscreen hides other windows. With the module's telemetry
/// (TelemetryMonitor) it shows the renderer's own figures and needs no ETW session.
/// </summary>
sealed class OverlayForm : Form
{
    const int W = 400, H = 214;            // ETW only
    const int HTelemetry = 316, HCpuRow = 36, HGeneratedRow = 18;
    const int VK_F6 = 0x75;

    // categorical slots 1-7 (dark-surface steps) + neutral for the system fold
    static readonly Color[] GroupColors =
    {
        C("#338ced"), C("#e76624"), C("#00a888"), C("#d28e05"),
        C("#e24d8b"), C("#0aac23"), C("#9887ef"), C("#5c5c5a"),
    };
    static readonly Color Surface = C("#141414"), Grid = C("#2e2e2c"), TextMain = C("#efefef"),
        TextDim = C("#9c9c9c"), Rec = C("#eb6263"), Threshold = C("#dc3c3d");
    static Color C(string hex) => ColorTranslator.FromHtml(hex);

    readonly System.Windows.Forms.Timer timer = new() { Interval = 50 };
    readonly Font fontBig = new("Segoe UI Semibold", 15f, GraphicsUnit.Pixel);
    readonly Font font = new("Segoe UI", 12f, GraphicsUnit.Pixel);
    readonly Font fontSmall = new("Segoe UI", 10.5f, GraphicsUnit.Pixel);
    bool hiddenByUser, f6Was;

    public OverlayForm()
    {
        FormBorderStyle = FormBorderStyle.None;
        ShowInTaskbar = false;
        TopMost = true;
        StartPosition = FormStartPosition.Manual;
        Size = new Size(W, H);
        BackColor = Surface;
        Opacity = 0.9;
        DoubleBuffered = true;
        Text = "gthruster64 overlay";
        timer.Tick += (_, _) => Tick();
        timer.Start();
    }

    protected override bool ShowWithoutActivation => true;

    protected override CreateParams CreateParams
    {
        get
        {
            var cp = base.CreateParams;
            // layered + transparent = click-through; toolwindow = no alt-tab entry; noactivate = never steals focus
            cp.ExStyle |= 0x80000 | 0x20 | 0x80 | 0x08000000 | 0x8;
            return cp;
        }
    }

    static int WantedHeight()
    {
        var tm = TelemetryMonitor.Current;
        if (tm == null || !tm.Connected) return H;
        return HTelemetry + (Live.KernelOk ? HCpuRow : 0) + (Generates(Tail(tm.Frames(10000), 1000)) ? HGeneratedRow : 0);
    }
    static bool Generates(List<TmFrame> frames) => frames.Any(f => f.Generated > 0);

    void Tick()
    {
        var game = FindGameWindow(Live.GamePid);
        bool gameInFront = game != IntPtr.Zero && GetForegroundWindow() == game;
        bool f6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0 && gameInFront;
        if (f6 && !f6Was) hiddenByUser = !hiddenByUser;
        f6Was = f6;

        bool show = !hiddenByUser && gameInFront;
        if (show)
        {
            GetWindowRect(game, out var r);
            int h = WantedHeight();
            if (Height != h) Size = new Size(W, h);
            int x = r.Right - W - 12, y = r.Top + 40;
            if (Left != x || Top != y) Location = new Point(x, y);
            if (!Visible) Show();
            SetWindowPos(Handle, (IntPtr)(-1), 0, 0, 0, 0, 0x0001 | 0x0002 | 0x0010); // HWND_TOPMOST, no size/move/activate
            Invalidate();
        }
        else if (Visible) Hide();
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        var g = e.Graphics;
        g.SmoothingMode = SmoothingMode.None;
        g.TextRenderingHint = TextRenderingHint.ClearTypeGridFit;
        g.Clear(Surface);
        using var dim = new SolidBrush(TextDim);
        using var main = new SolidBrush(TextMain);

        var tm = TelemetryMonitor.Current;
        if (tm != null && tm.Connected) PaintTelemetry(g, tm, dim, main);
        else PaintEtw(g, dim, main);
    }

    void PaintEtw(Graphics g, Brush dim, Brush main)
    {
        var frames = Live.Recent(6000);
        var last1s = frames.Where(f => f.T + f.Dur >= (frames.Count > 0 ? frames[^1].T + frames[^1].Dur - 1000 : 0)).ToList();

        // header: fps, 1% low (last 6 s), frame time
        int pad = 12;
        if (frames.Count >= 2)
        {
            double fps = last1s.Count / Math.Max(0.001, last1s.Sum(f => f.Dur) / 1000);
            var sorted = frames.Select(f => f.Dur).OrderByDescending(d => d).ToList();
            int k = Math.Max(1, sorted.Count / 100);
            double low1 = 1000 / sorted.Take(k).Average();
            double ms = last1s.Average(f => f.Dur);
            g.DrawString($"{fps:0} fps", fontBig, main, pad, 8);
            g.DrawString($"1% low {low1:0}   ·   {ms:0.0} ms", font, dim, pad + 78, 12);
        }
        else
        {
            string why = Live.GamePid < 0 ? "waiting for Garry's Mod"
                : !Live.FrameEventsSeen ? "waiting for frames" : "collecting";
            g.DrawString(why, font, dim, pad, 12);
        }

        // recording state, top right
        string rec; Brush recBrush;
        if (Live.Recording)
        {
            var t = Live.RecordClock.Elapsed;
            rec = $"● REC {(int)t.TotalMinutes}:{t.Seconds:00}" + (Live.Markers > 0 ? $"  F9×{Live.Markers}" : "");
            recBrush = new SolidBrush(Rec);
        }
        else { rec = Live.Status; recBrush = new SolidBrush(TextDim); }
        var rs = g.MeasureString(rec, font);
        g.DrawString(rec, font, recBrush, W - pad - rs.Width, 12);
        recBrush.Dispose();

        // frame-time graph, last 6 s
        var plot = new Rectangle(pad + 38, 40, W - pad * 2 - 38, 112);
        double yMax = 34;
        if (frames.Count > 0)
        {
            var d = frames.Select(f => f.Dur).OrderBy(x => x).ToList();
            yMax = Math.Clamp(d[(int)(d.Count * 0.99)] * 1.15, 34, 120);
        }
        using (var gp = new Pen(Grid))
        {
            foreach (var (v, label) in new[] { (16.7, "60fps"), (33.3, "30fps") })
            {
                if (v > yMax) continue;
                int y = plot.Bottom - (int)(v / yMax * plot.Height);
                g.DrawLine(gp, plot.Left, y, plot.Right, y);
                g.DrawString(label, fontSmall, dim, pad, y - 7);
            }
            g.DrawLine(gp, plot.Left, plot.Bottom, plot.Right, plot.Bottom);
        }
        if (frames.Count > 0)
        {
            double tEnd = frames[^1].T + frames[^1].Dur, tStart = tEnd - 6000;
            var brushes = GroupColors.Select(c => new SolidBrush(c)).ToArray();
            using var plain = new SolidBrush(TextDim);
            g.SetClip(plot);
            foreach (var f in frames)
            {
                float x0 = plot.Left + (float)((f.T - tStart) / 6000 * plot.Width);
                float x1 = plot.Left + (float)((f.T + f.Dur - tStart) / 6000 * plot.Width);
                float w = Math.Max(1f, x1 - x0 - (x1 - x0 > 4 ? 1 : 0));
                float sum = f.G.Sum();
                if (sum <= 0.01f)
                {
                    float h = (float)(f.Dur / yMax * plot.Height);
                    g.FillRectangle(plain, x0, plot.Bottom - h, w, h);
                    continue;
                }
                float scale = (float)f.Dur / sum, acc = 0;
                for (int i = 0; i < Live.Groups; i++)
                {
                    float v = f.G[i] * scale; if (v <= 0) continue;
                    float yTop = plot.Bottom - (float)((acc + v) / yMax * plot.Height);
                    float yBot = plot.Bottom - (float)(acc / yMax * plot.Height);
                    g.FillRectangle(brushes[i], x0, yTop, w, yBot - yTop);
                    acc += v;
                }
            }
            g.ResetClip();
            foreach (var b in brushes) b.Dispose();
        }

        DrawCpuSplit(g, plot.Bottom + 12, last1s, dim, main);
        var tm = TelemetryMonitor.Current;
        g.DrawString(tm != null ? $"F6 hide · F9 mark · F11 rec · telemetry: {tm.Status}" : "F6 hide · F9 mark · F11 rec",
            fontSmall, dim, pad, H - 20);
    }

    /// <summary>Last second from ETW: where a frame's time goes, as a split bar + the top three.</summary>
    void DrawCpuSplit(Graphics g, int by, List<LiveFrame> last1s, Brush dim, Brush main)
    {
        const int pad = 12;
        if (Live.KernelOk && last1s.Count > 0)
        {
            var avg = new double[Live.Groups];
            foreach (var f in last1s) for (int i = 0; i < Live.Groups; i++) avg[i] += f.G[i];
            double tot = avg.Sum();
            for (int i = 0; i < Live.Groups; i++) avg[i] /= last1s.Count;
            if (tot > 0)
            {
                float x = pad, barW = W - pad * 2;
                for (int i = 0; i < Live.Groups; i++)
                {
                    float w = (float)(avg[i] / (tot / last1s.Count) * barW);
                    if (w < 0.5f) continue;
                    using var b = new SolidBrush(GroupColors[i]);
                    g.FillRectangle(b, x, by, Math.Max(1, w - 2), 8);
                    x += w;
                }
                var top = Enumerable.Range(0, Live.Groups).OrderByDescending(i => avg[i]).Take(3).ToArray();
                float tx = pad;
                foreach (var i in top)
                {
                    using var b = new SolidBrush(GroupColors[i]);
                    g.FillRectangle(b, tx, by + 20, 9, 9);
                    var s = $"{Live.GroupNames[i]} {avg[i]:0.0} ms";
                    g.DrawString(s, font, main, tx + 13, by + 15);
                    tx += 13 + g.MeasureString(s, font).Width + 10;
                }
            }
        }
        else if (!Live.KernelOk)
        {
            g.DrawString("CPU breakdown unavailable: frame times only", fontSmall, dim, pad, by + 4);
        }
    }

    // ---- telemetry from the module (no ETW needed)

    static readonly Color GameColor = GroupColors[0], RenderWaitColor = GroupColors[1], ShaderColor = GroupColors[4],
        DrawColor = GroupColors[2], RecordColor = GroupColors[6], PresentColor = GroupColors[3], GpuWaitColor = GroupColors[5];

    static List<TmFrame> Tail(List<TmFrame> frames, double ms)
    {
        double acc = 0; int i = frames.Count;
        while (i > 0 && acc < ms) acc += frames[--i].FrameMs;
        return frames.GetRange(i, frames.Count - i);
    }

    void PaintTelemetry(Graphics g, TelemetryMonitor tm, Brush dim, Brush main)
    {
        const int pad = 12;
        int h = Height;
        var st = tm.State ?? new TmState();
        var hist = tm.Frames(10000);
        var last1 = Tail(hist, 1000);
        var graph = Tail(hist, 6000);
        double freq = tm.QpcFrequency;
        using var shaderBrush = new SolidBrush(ShaderColor);

        // header: fps, 1% low (last 10 s), frame time; right: benchmark / recording / renderer
        if (last1.Count >= 2)
        {
            double fps = last1.Count / Math.Max(0.001, last1.Sum(f => f.FrameMs) / 1000);
            var asc = hist.Select(f => (double)f.FrameMs).OrderBy(x => x).ToList();
            var big = $"{fps:0} fps";
            g.DrawString(big, fontBig, main, pad, 8);
            g.DrawString($"1% low {Bench.LowFps(asc, 0.01):0}   ·   {last1.Average(f => f.FrameMs):0.0} ms", font, dim,
                pad + g.MeasureString(big, fontBig).Width + 6, 12);
        }
        else g.DrawString("waiting for frames", font, dim, pad, 12);

        string right; Color rc = TextDim;
        if (tm.Benchmarking) { var t = tm.BenchClock.Elapsed; right = $"● {(tm.Profiling ? "RECORDING + PROFILE" : "BENCH")} {(int)t.TotalMinutes}:{t.Seconds:00}"; rc = Rec; }
        else if (Live.Recording) { var t = Live.RecordClock.Elapsed; right = $"● REC {(int)t.TotalMinutes}:{t.Seconds:00}"; rc = Rec; }
        else right = Tm.RendererName(st.Renderer) + (st.SafeMode ? " · safe mode" : "");
        using (var rb = new SolidBrush(rc))
        {
            var rs = g.MeasureString(right, font);
            g.DrawString(right, font, rb, W - pad - rs.Width, 12);
        }

        // frame-time graph, last 6 s: game thread, its wait for the render thread, a shader mark on top
        var plot = new Rectangle(pad + 38, 40, W - pad * 2 - 38, 84);
        double yMax = 34;
        if (graph.Count > 0)
        {
            var d = graph.Select(f => (double)f.FrameMs).OrderBy(x => x).ToList();
            yMax = Math.Clamp(d[(int)(d.Count * 0.99)] * 1.15, 34, 120);
        }
        using (var gp = new Pen(Grid))
        {
            foreach (var (v, label) in new[] { (16.7, "60fps"), (33.3, "30fps") })
            {
                if (v > yMax) continue;
                int y = plot.Bottom - (int)(v / yMax * plot.Height);
                g.DrawLine(gp, plot.Left, y, plot.Right, y);
                g.DrawString(label, fontSmall, dim, pad, y - 7);
            }
            g.DrawLine(gp, plot.Left, plot.Bottom, plot.Right, plot.Bottom);
        }
        if (graph.Count > 0)
        {
            double tEnd = graph[^1].QpcEnd * 1000.0 / freq, tStart = tEnd - 6000;
            using var game = new SolidBrush(GameColor);
            using var wait = new SolidBrush(RenderWaitColor);
            g.SetClip(plot);
            foreach (var f in graph)
            {
                double e = f.QpcEnd * 1000.0 / freq;
                float x0 = plot.Left + (float)((e - f.FrameMs - tStart) / 6000 * plot.Width);
                float x1 = plot.Left + (float)((e - tStart) / 6000 * plot.Width);
                float w = Math.Max(1f, x1 - x0 - (x1 - x0 > 4 ? 1 : 0));
                float total = (float)(f.FrameMs / yMax * plot.Height);
                float wh = (float)(Math.Min(f.RenderWaitMs, f.FrameMs) / yMax * plot.Height);
                g.FillRectangle(game, x0, plot.Bottom - total, w, total - wh);
                if (wh > 0) g.FillRectangle(wait, x0, plot.Bottom - wh, w, wh);
                if (f.ShadersCompiled > 0 || f.WaitingShaders > 0) g.FillRectangle(shaderBrush, x0, plot.Bottom - total - 3, w, 3);
            }
            g.ResetClip();
        }
        int y0 = plot.Bottom + 4;
        float lx = plot.Left;
        foreach (var (c, s) in new[] { (GameColor, "game"), (RenderWaitColor, "waiting for render thread"), (ShaderColor, "shader work") })
        {
            using var b = new SolidBrush(c);
            g.FillRectangle(b, lx, y0 + 4, 7, 7);
            g.DrawString(s, fontSmall, dim, lx + 10, y0);
            lx += 10 + g.MeasureString(s, fontSmall).Width + 8;
        }

        // percentiles of the last 10 s
        int y1 = y0 + 18;
        if (hist.Count > 0)
        {
            var asc = hist.Select(f => (double)f.FrameMs).OrderBy(x => x).ToList();
            g.DrawString($"{asc.Sum() / 1000:0} s:  p50 {Bench.Percentile(asc, 50):0.0}  ·  p95 {Bench.Percentile(asc, 95):0.0}  ·  " +
                $"p99 {Bench.Percentile(asc, 99):0.0}  ·  max {asc[^1]:0.0} ms", font, main, pad, y1);
        }
        // everything else in the overlay is of the game's own frames
        int generatedRow = Generates(last1) ? HGeneratedRow : 0;
        if (generatedRow > 0)
        {
            double seconds = Math.Max(0.001, last1.Sum(f => f.FrameMs) / 1000);
            g.DrawString(Bench.ShownLine(last1.Count / seconds, last1.Sum(f => (long)f.Generated) / seconds), font, main, pad, y1 + generatedRow);
        }

        // render thread, last second
        int y2 = y1 + 22 + generatedRow;
        bool renderer = last1.Any(f => f.DrawMs > 0 || f.PresentMs > 0 || f.GpuWaitMs > 0);
        if (renderer && last1.Count > 0)
        {
            double draw = last1.Average(f => f.DrawMs), rec = last1.Average(f => f.RecordMs), present = last1.Average(f => f.PresentMs),
                gpu = last1.Average(f => f.GpuWaitMs), frameMs = last1.Average(f => f.FrameMs);
            g.DrawString("render thread", fontSmall, dim, pad, y2);
            var gpuTimed = last1.Where(f => f.GpuMs > 0).ToList();
            var dr = $"{last1.Average(f => (double)f.Draws):N0} draws" + (last1.Sum(f => (long)f.Skipped) > 0 ? $" · {last1.Average(f => (double)f.Skipped):0} skipped" : "") +
                (gpuTimed.Count > 0 ? $" · GPU {gpuTimed.Average(f => f.GpuMs):0.0} ms" : "") +
                (last1.Any(f => f.RenderBusyMs > 0) ? $" · busy {last1.Average(f => f.RenderBusyMs):0.0} ms" : "");
            g.DrawString(dr, fontSmall, main, W - pad - g.MeasureString(dr, fontSmall).Width, y2);
            var parts = new[] { (DrawColor, "draw", Math.Max(0, draw - rec)), (RecordColor, "record", rec), (PresentColor, "present", present), (GpuWaitColor, "GPU wait", gpu) };
            float x = pad, barW = W - pad * 2;
            foreach (var (c, _, v) in parts)
            {
                float w = (float)(v / Math.Max(frameMs, draw + present + gpu) * barW);
                if (w < 0.5f) continue;
                using var b = new SolidBrush(c);
                g.FillRectangle(b, x, y2 + 17, Math.Max(1, w - 2), 8);
                x += w;
            }
            float tx = pad;
            foreach (var (c, name, v) in parts)
            {
                using var b = new SolidBrush(c);
                g.FillRectangle(b, tx, y2 + 33, 7, 7);
                var s = $"{name} {v:0.0}";
                g.DrawString(s, fontSmall, main, tx + 10, y2 + 29);
                tx += 10 + g.MeasureString(s, fontSmall).Width + 6;
            }
            g.DrawString("ms", fontSmall, dim, tx, y2 + 29);
        }
        else g.DrawString($"{Tm.RendererName(st.Renderer)} renderer: no render thread figures", fontSmall, dim, pad, y2);

        // shaders: compiling now, rates, the last few compiled
        int y3 = y2 + 50;
        g.DrawString("shaders", fontSmall, dim, pad, y3 + 1);
        string now = st.ShadersCompiling > 0 ? $"compiling {st.ShadersCompiling} · queued {st.ShadersQueued}" : st.ShadersQueued > 0 ? $"queued {st.ShadersQueued}" : "idle";
        g.DrawString(now, font, st.ShadersCompiling > 0 ? shaderBrush : dim, pad + 50, y3);
        double secs = Math.Max(0.001, last1.Sum(f => f.FrameMs) / 1000);
        var rate = $"{last1.Sum(f => (long)f.ShadersCompiled) / secs:0}/s compiled";
        g.DrawString(rate, font, main, W - pad - g.MeasureString(rate, font).Width, y3);
        long waited = last1.Sum(f => (long)f.WaitingShaders);
        g.DrawString($"cache hits {tm.FromCacheTotal:N0} · prefetched {tm.PrefetchedTotal:N0} · draws waiting {waited / secs:0}/s · {st.ShadersTotal:N0} in memory",
            fontSmall, dim, pad, y3 + 18);
        int ly = y3 + 34;
        if (st.ShadersCompiling > 0 && st.CompilingNow.Length > 0)
        {
            g.DrawString("now  " + st.CompilingNow, fontSmall, shaderBrush, pad, ly);
            ly += 14;
        }
        foreach (var r in tm.RecentShaders(4000, st.ShadersCompiling > 0 ? 2 : 3))
        {
            long age = Environment.TickCount64 - r.At;
            int a = age < 2500 ? 255 : (int)Math.Max(60, 255 - (age - 2500) * 195 / 1500);
            using var b = new SolidBrush(Color.FromArgb(a, r.Kind == Tm.EventHitch ? Rec : TextMain));
            var label = r.Kind == Tm.EventHitch ? $"hitch {r.Ms:0} ms  {r.Name}" : $"{r.Name}  {r.Ms:0} ms";
            g.DrawString(label, fontSmall, b, pad, ly);
            ly += 14;
        }

        // ETW CPU breakdown when an elevated session runs too
        if (Live.KernelOk) DrawCpuSplit(g, HTelemetry - 18 + generatedRow, Live.Recent(1000), dim, main);

        // a finished benchmark: the summary over the graph for a few seconds
        if (tm.LastResultAt > 0 && (tm.WritingReport || Environment.TickCount64 - tm.LastResultAt < 8000)) DrawBenchResult(g, tm, new Rectangle(pad, 38, W - pad * 2, 90), dim, main);

        g.DrawString(Live.Recording ? "F6 hide · F9 mark · F11 rec · F10 benchmark" : "F6 hide · F10 record benchmark + profile", fontSmall, dim, pad, h - 20);
    }

    void DrawBenchResult(Graphics g, TelemetryMonitor tm, Rectangle box, Brush dim, Brush main)
    {
        using (var bg = new SolidBrush(Surface)) g.FillRectangle(bg, box);
        using (var border = new Pen(Grid)) g.DrawRectangle(border, box);
        var r = tm.LastResult;
        int x = box.Left + 10, y = box.Top + 8;
        if (r == null) { g.DrawString($"Benchmark not saved: {tm.LastError}", font, main, x, y); return; }
        g.DrawString($"Benchmark saved: {r.Name}", font, main, x, y);
        if (r.Frames == 0) { g.DrawString("no frames were recorded", font, dim, x, y + 20); return; }
        g.DrawString($"{r.AvgFps:0.0} fps avg   ·   1% low {r.Low1Fps:0.0}   ·   0.1% low {r.Low01Fps:0.0}", font, main, x, y + 22);
        g.DrawString($"median {r.MedianMs:0.00} ms · p99 {r.P99Ms:0.00} ms · stutters {r.Stutters2xMedian}", font, dim, x, y + 42);
        string report = tm.WritingReport ? "writing the report ..."
            : tm.LastReportPath != null ? "report: " + tm.LastReportPath
            : tm.LastReportError != null ? "report not written: " + tm.LastReportError
            : $"{r.Frames:N0} frames in {r.DurationS:0.0} s · {r.ShadersCompiled} shaders compiled";
        g.DrawString(report, fontSmall, dim, new RectangleF(x, y + 62, box.Width - 20, 18), new StringFormat { Trimming = StringTrimming.EllipsisPath, FormatFlags = StringFormatFlags.NoWrap });
    }

    protected override void Dispose(bool disposing)
    {
        if (disposing) { timer.Dispose(); fontBig.Dispose(); font.Dispose(); fontSmall.Dispose(); }
        base.Dispose(disposing);
    }

    // ---- window lookup without opening a handle to the game process ----
    static IntPtr FindGameWindow(int pid)
    {
        if (pid <= 0) return IntPtr.Zero;
        IntPtr best = IntPtr.Zero; long bestArea = 0;
        EnumWindows((h, _) =>
        {
            GetWindowThreadProcessId(h, out var p);
            if (p == pid && IsWindowVisible(h) && GetWindowRect(h, out var r))
            {
                long area = (long)(r.Right - r.Left) * (r.Bottom - r.Top);
                if (area > bestArea) { bestArea = area; best = h; }
            }
            return true;
        }, IntPtr.Zero);
        return best;
    }

    public static Thread Launch(out Func<OverlayForm> get)
    {
        OverlayForm form = null;
        var ready = new ManualResetEventSlim();
        var t = new Thread(() =>
        {
            Application.EnableVisualStyles();
            form = new OverlayForm();
            _ = form.Handle; // create the window now so it can be closed from another thread
            ready.Set();
            Application.Run(new ApplicationContext()); // form shows itself when the game is in front
        }) { IsBackground = true, Name = "gthruster64-overlay" };
        t.SetApartmentState(ApartmentState.STA);
        t.Start();
        ready.Wait();
        get = () => form;
        return t;
    }

    public static void RenderPreview(string png, bool telemetry = false, bool result = false, bool generated = false)
    {
        if (telemetry) { RenderTelemetryPreview(png, result, generated); return; }
        var rnd = new Random(7);
        double t = 0;
        for (int i = 0; i < 400; i++)
        {
            var f = new LiveFrame { T = t };
            f.G[Live.GLua] = (float)(7 + rnd.NextDouble() * 3); f.G[Live.GGame] = (float)(4 + rnd.NextDouble() * 2);
            f.G[Live.GRender] = (float)(4 + rnd.NextDouble() * 2); f.G[Live.GDriver] = (float)(2 + rnd.NextDouble());
            f.G[Live.GWaitGpu] = (float)(rnd.NextDouble() * 2); f.G[Live.GSystem] = 0.8f;
            if (i % 97 == 50) f.G[Live.GLua] += 30;
            if (i % 131 == 70) f.G[Live.GWaitOther] += 45;
            f.Dur = f.G.Sum();
            Live.Push(f); t += f.Dur;
        }
        Live.KernelOk = true; Live.GamePid = 1; Live.FrameEventsSeen = true;
        Live.Recording = true; Live.Markers = 2;
        using var form = new OverlayForm();
        using var bmp = new Bitmap(W, H);
        form.DrawToBitmap(bmp, new Rectangle(0, 0, W, H));
        bmp.Save(png);
        Console.WriteLine(Path.GetFullPath(png));
    }

    /// <summary>The telemetry layout from a synthetic block (TelemetryWriter), rendered to a PNG.</summary>
    static void RenderTelemetryPreview(string png, bool result, bool generated)
    {
        int pid = Environment.ProcessId;
        using var w = new TelemetryWriter(pid, Tm.RendererD3D12, "0.9.0", "test-build", "gm_construct");
        var rnd = new Random(7);
        long qpc = Stopwatch.GetTimestamp() - Stopwatch.Frequency * 12;
        string[] names = { "vertexlit_and_unlit_generic_ps30", "lightmappedgeneric_ps30", "water_ps30" };
        for (int i = 0; i < 1500; i++)
        {
            var f = new TmFrame
            {
                FrameMs = (float)(6.8 + rnd.NextDouble() * 0.6), GameMs = 4f, RenderWaitMs = (float)(0.6 + rnd.NextDouble() * 0.5),
                DrawMs = 2.8f, RecordMs = 1.2f, PresentMs = 0.4f, GpuWaitMs = 1.6f, Draws = (uint)(2900 + rnd.Next(200)), Generated = generated ? 1u : 0,
            };
            if (generated) { f.FrameMs += 7; f.RenderWaitMs += 7; }
            if (i % 300 > 280) { f.ShadersCompiled = 1; f.ShaderMs = 3; f.FrameMs += 3; f.WaitingShaders = 4; }
            if (i % 517 == 300) f.FrameMs += 38;
            qpc += (long)(f.FrameMs / 1000 * Stopwatch.Frequency);
            f.QpcEnd = qpc;
            w.WriteFrame(f);
            if (f.ShadersCompiled > 0) w.WriteEvent(Tm.EventShaderCompiled, 12, 3, 1, names[i % 3]);
            if (i % 9 == 0) w.WriteEvent(Tm.EventShaderFromCache, 0.1f, 0, 0, names[i % 3]);
        }
        for (int i = 0; i < 400; i++) w.WriteEvent(Tm.EventShaderPrefetched, 0.5f, 0, 0, names[i % 3]);
        w.SetLive(2, 7, 1834, 412, "skin_ps30 (static 12, dynamic 3)");
        using var tm = new TelemetryMonitor(pid, hotkey: false);
        for (int i = 0; i < 100 && tm.Frames(10000).Count < 1000; i++) Thread.Sleep(20);
        Thread.Sleep(50);
        if (result)
        {
            tm.LastResult = new BenchResult { Name = "bench-20261215-101500", Frames = 8640, DurationS = 60, AvgFps = 144, Low1Fps = 98.2, Low01Fps = 61.4, MedianMs = 6.91, P99Ms = 10.4, Stutters2xMedian = 3, ShadersCompiled = 41 };
            tm.LastResultAt = Environment.TickCount64;
        }
        Live.GamePid = pid;
        using var form = new OverlayForm();
        int h = WantedHeight();
        form.Size = new Size(W, h);
        using var bmp = new Bitmap(W, h);
        form.DrawToBitmap(bmp, new Rectangle(0, 0, W, h));
        bmp.Save(png);
        Console.WriteLine(Path.GetFullPath(png));
    }

    public void CloseFromAnyThread()
    {
        try { BeginInvoke(() => { Close(); Application.ExitThread(); }); } catch { }
    }

    [StructLayout(LayoutKind.Sequential)] struct RECT { public int Left, Top, Right, Bottom; }
    delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumWindowsProc cb, IntPtr lParam);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr hWnd);
    [DllImport("user32.dll")] static extern bool GetWindowRect(IntPtr hWnd, out RECT r);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern short GetAsyncKeyState(int vKey);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr hWnd, IntPtr after, int x, int y, int cx, int cy, uint flags);
}
