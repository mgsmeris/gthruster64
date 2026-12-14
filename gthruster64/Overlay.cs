using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Text;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace GThruster64;

/// <summary>
/// A separate, click-through, always-on-top window drawn over the game window.
/// Nothing is injected into the game. Needs the game in windowed or borderless
/// mode; exclusive fullscreen hides other windows.
/// </summary>
sealed class OverlayForm : Form
{
    const int W = 400, H = 214;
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

    void Tick()
    {
        bool f6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0;
        if (f6 && !f6Was) hiddenByUser = !hiddenByUser;
        f6Was = f6;

        var game = FindGameWindow(Live.GamePid);
        bool gameInFront = game != IntPtr.Zero && GetForegroundWindow() == game;
        bool show = !hiddenByUser && gameInFront;
        if (show)
        {
            GetWindowRect(game, out var r);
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

        // last second: where a frame's time goes, as a split bar + the top three
        int by = plot.Bottom + 12;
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
        g.DrawString("F6 hide · F9 mark · F11 rec", fontSmall, dim, pad, H - 20);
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

    public static void RenderPreview(string png)
    {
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
