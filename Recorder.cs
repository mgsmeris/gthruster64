using System.Diagnostics;
using System.Diagnostics.Tracing;
using System.Runtime.InteropServices;
using System.Security.Principal;

namespace GThruster64;

[EventSource(Name = "GThruster64-Markers", Guid = "c78007ef-a736-52bd-2058-3cee4ed1297b")]   // GUID of the old name: older captures still decode
sealed class Markers : EventSource
{
    public static readonly Markers Log = new();
    public const int StutterId = 1, StartId = 2, StopId = 3;

    [Event(StutterId, Level = EventLevel.Informational)]
    public void Stutter(int index) => WriteEvent(StutterId, index);

    [Event(StartId, Level = EventLevel.Informational)]
    public void SessionStart() => WriteEvent(StartId);

    [Event(StopId, Level = EventLevel.Informational)]
    public void SessionStop() => WriteEvent(StopId);
}

static class Providers
{
    public static readonly Guid D3D9 = new("783ACA0A-790E-4D7F-8451-AA850511C6B9");
    public static readonly Guid DxgKrnl = new("802EC45A-1E99-4B83-9920-87C98277BA9D");
    public static readonly Guid Dxgi = new("CA11C036-0102-4A2D-A6AD-F03CFED5D3C9");
    public static readonly Guid InGame = new("6F1B7C2E-9A4D-4E3B-8C51-2D7E9F0A4B13"); // gthruster64-ingame.dll (TraceLogging)
    public static Guid MarkerGuid => EventSource.GetGuid(typeof(Markers));
}

static class Recorder
{
    const int VK_F9 = 0x78;
    [DllImport("user32.dll")] static extern short GetAsyncKeyState(int vKey);

    const int VK_F11 = 0x7A;

    static bool KeyDown(int vk) => (GetAsyncKeyState(vk) & 0x8000) != 0;

    /// <summary>
    /// Armed mode (default): waits for the game, then F11 in game starts and stops the
    /// recording, so loading and joining the server are never part of the trace.
    /// With startNow the recording starts at once.
    /// </summary>
    public static bool Record(string etlPath, int maxSeconds, double intervalMs, bool startNow, bool overlay = true, bool inject = true)
    {
        if (!new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
        {
            Console.Error.WriteLine("Recording needs an elevated (Run as administrator) terminal: kernel tracing requires it.");
            return false;
        }

        Live.Status = "waiting for game";
        using var live = overlay ? StartOverlay() : null;

        var stop = false;
        ConsoleCancelEventHandler onCancel = (_, e) => { e.Cancel = true; stop = true; };
        Console.CancelKeyPress += onCancel;
        try
        {
            if (!startNow)
            {
                if (!GameRunning())
                {
                    Console.WriteLine("Waiting for Garry's Mod to start ... (Ctrl+C to quit)");
                    while (!stop && !GameRunning()) Thread.Sleep(1000);
                }
                if (stop) return false;
                Live.Status = "F11 = start recording";
                if (inject && Injector.FindGame() is { } game) Injector.Inject(game);
                Console.WriteLine("Garry's Mod is running. Load in and join the server, then go where it stutters.");
                Console.WriteLine("  F11 in game = start recording");
                while (!stop && !KeyDown(VK_F11)) Thread.Sleep(10);
                while (KeyDown(VK_F11)) Thread.Sleep(10); // wait for release
                if (stop) return false;
            }

            _ = Markers.Log; // register the provider before the session enables it
            var profile = Path.Combine(Path.GetTempPath(), "gthruster64.wprp");
            File.WriteAllText(profile, BuildProfile());

            Wpr("-cancel", quiet: true);
            int interval100ns = Math.Clamp((int)Math.Round(intervalMs * 10000), 1221, 10000000);
            Wpr($"-setprofint {interval100ns}");
            if (Wpr($"-start \"{profile}\"!GThruster64 -filemode") != 0)
            {
                Console.Error.WriteLine("wpr -start failed.");
                Wpr("-setprofint 10000", quiet: true);
                return false;
            }

            Markers.Log.SessionStart();
            Live.Markers = 0;
            Live.RecordClock.Restart();
            Live.Recording = true;
            Injector.SetProfiling(true);
            Console.Beep(880, 120);
            Console.WriteLine($"RECORDING (max {maxSeconds / 60.0:0.#} min, sampling every {interval100ns / 10000.0:0.###} ms)");
            Console.WriteLine("  F9  in game = mark a stutter you felt");
            Console.WriteLine("  F11 in game = stop recording   (or Ctrl+C here)");

            var sw = Stopwatch.StartNew();
            bool f9Was = false;
            int marks = 0, lastShown = 0;
            while (!stop && sw.Elapsed.TotalSeconds < maxSeconds)
            {
                bool f9 = KeyDown(VK_F9);
                if (f9 && !f9Was)
                {
                    Markers.Log.Stutter(++marks);
                    Live.Markers = marks;
                    Console.WriteLine($"  marker {marks} at {sw.Elapsed.TotalSeconds:0.0}s");
                }
                f9Was = f9;
                if (KeyDown(VK_F11)) break;
                int s = (int)sw.Elapsed.TotalSeconds;
                if (s >= lastShown + 30) { lastShown = s; Console.WriteLine($"  {s / 60}:{s % 60:00} recorded"); }
                Thread.Sleep(5);
            }
            Injector.SetProfiling(false);
            Markers.Log.SessionStop();
            Live.Recording = false;
            Live.Status = "saving trace ...";
            Console.Beep(440, 120);

            Console.WriteLine($"Stopped after {sw.Elapsed.TotalSeconds:0}s. Merging the trace (this can take a minute) ...");
            Directory.CreateDirectory(Path.GetDirectoryName(etlPath)!);
            int rc = Wpr($"-stop \"{etlPath}\"");
            Wpr("-setprofint 10000", quiet: true); // restore the Windows default (1 ms)
            if (rc != 0 || !File.Exists(etlPath))
            {
                Console.Error.WriteLine("wpr -stop failed.");
                return false;
            }
            Console.WriteLine($"Trace: {etlPath} ({new FileInfo(etlPath).Length / 1048576} MB)");
            return true;
        }
        finally
        {
            Console.CancelKeyPress -= onCancel;
        }
    }

    sealed class OverlayHandle : IDisposable
    {
        public LiveMonitor Monitor; public Func<OverlayForm> Form; public TelemetryMonitor Telemetry;
        public void Dispose() { Form?.Invoke()?.CloseFromAnyThread(); Monitor?.Dispose(); Telemetry?.Dispose(); }
    }

    static OverlayHandle StartOverlay()
    {
        var h = new OverlayHandle { Monitor = new LiveMonitor() };
        if (!h.Monitor.Start()) { h.Monitor.Dispose(); return null; }
        h.Telemetry = new TelemetryMonitor(0, hotkey: true);   // the module's own figures when it publishes them
        OverlayForm.Launch(out h.Form);
        Console.WriteLine("Overlay on (shows over the game in windowed / borderless mode, F6 hides it).");
        return h;
    }

    /// <summary>Overlay only, no recording. Runs until Ctrl+C.</summary>
    public static bool LiveOnly()
    {
        if (!new WindowsPrincipal(WindowsIdentity.GetCurrent()).IsInRole(WindowsBuiltInRole.Administrator))
        {
            Console.Error.WriteLine("The live overlay needs an elevated (Run as administrator) terminal: it reads kernel events.");
            return false;
        }
        using var live = StartOverlay();
        if (live == null) return false;
        Live.Status = "live (not recording)";
        var done = new ManualResetEventSlim();
        Console.CancelKeyPress += (_, e) => { e.Cancel = true; done.Set(); };
        Console.WriteLine("Live overlay running. Ctrl+C to quit.");
        done.Wait();
        return true;
    }

    static bool GameRunning() =>
        Process.GetProcessesByName("gmod").Length + Process.GetProcessesByName("gmod_win64").Length > 0;

    static int Wpr(string args, bool quiet = false)
    {
        var psi = new ProcessStartInfo("wpr.exe", args)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };
        using var p = Process.Start(psi)!;
        var output = p.StandardOutput.ReadToEnd() + p.StandardError.ReadToEnd();
        p.WaitForExit();
        if (!quiet && p.ExitCode != 0) Console.Error.WriteLine($"wpr {args}\n{output.Trim()}");
        return p.ExitCode;
    }

    static string BuildProfile() => $$"""
<?xml version="1.0" encoding="utf-8"?>
<WindowsPerformanceRecorder Version="1.0" Author="gthruster64">
  <Profiles>
    <SystemCollector Id="PS_System" Name="NT Kernel Logger">
      <BufferSize Value="1024"/>
      <Buffers Value="160"/>
    </SystemCollector>
    <EventCollector Id="PS_Events" Name="gthruster64">
      <BufferSize Value="1024"/>
      <Buffers Value="64"/>
    </EventCollector>

    <SystemProvider Id="PS_Kernel">
      <Keywords>
        <Keyword Value="ProcessThread"/>
        <Keyword Value="Loader"/>
        <Keyword Value="CSwitch"/>
        <Keyword Value="ReadyThread"/>
        <Keyword Value="SampledProfile"/>
        <Keyword Value="DiskIO"/>
        <Keyword Value="FileIO"/>
        <Keyword Value="FileIOInit"/>
        <Keyword Value="HardFaults"/>
      </Keywords>
      <Stacks>
        <Stack Value="SampledProfile"/>
        <Stack Value="CSwitch"/>
        <Stack Value="ReadyThread"/>
      </Stacks>
    </SystemProvider>

    <EventProvider Id="PS_D3D9" Name="{{Providers.D3D9}}" Level="5"/>
    <EventProvider Id="PS_DXGI" Name="{{Providers.Dxgi}}" Level="5"/>
    <EventProvider Id="PS_Dxg" Name="{{Providers.DxgKrnl}}" Level="4">
      <Keywords><Keyword Value="0x1"/></Keywords>
    </EventProvider>
    <EventProvider Id="PS_Markers" Name="{{Providers.MarkerGuid}}" Level="5"/>
    <EventProvider Id="PS_InGame" Name="{{Providers.InGame}}" Level="5"/>

    <Profile Id="GThruster64.Verbose.File" Name="GThruster64" Description="gthruster64 frame profile" LoggingMode="File" DetailLevel="Verbose">
      <Collectors>
        <SystemCollectorId Value="PS_System">
          <SystemProviderId Value="PS_Kernel"/>
        </SystemCollectorId>
        <EventCollectorId Value="PS_Events">
          <EventProviders>
            <EventProviderId Value="PS_D3D9"/>
            <EventProviderId Value="PS_DXGI"/>
            <EventProviderId Value="PS_Dxg"/>
            <EventProviderId Value="PS_Markers"/>
            <EventProviderId Value="PS_InGame"/>
          </EventProviders>
        </EventCollectorId>
      </Collectors>
    </Profile>
  </Profiles>
</WindowsPerformanceRecorder>
""";
}
