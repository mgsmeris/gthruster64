using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace GThruster64;

/// <summary>Loads gthruster64-ingame.dll into the game and toggles its profiler.</summary>
static class Injector
{
    public static string DllPath => Path.Combine(AppContext.BaseDirectory, "gthruster64-ingame.dll");
    const string ProfileEvent = @"Local\GThruster64Profile";

    public static Process FindGame() =>
        Process.GetProcessesByName("gmod_win64").Concat(Process.GetProcessesByName("gmod")).FirstOrDefault();

    /// <summary>
    /// The game keeps a loaded DLL locked until it exits, so each build is injected as a
    /// copy named after its content hash: a rebuilt module loads next to the old one and
    /// takes over from it (see the quit event in gthruster64_dll.cpp).
    /// </summary>
    static string BuildCopy()
    {
        var hash = Convert.ToHexString(System.Security.Cryptography.SHA256.HashData(File.ReadAllBytes(DllPath)))[..10].ToLowerInvariant();
        var copy = Path.Combine(AppContext.BaseDirectory, $"gthruster64-ingame-{hash}.dll");
        if (!File.Exists(copy)) File.Copy(DllPath, copy);
        foreach (var old in Directory.GetFiles(AppContext.BaseDirectory, "gthruster64-ingame-*.dll"))
            if (!old.Equals(copy, StringComparison.OrdinalIgnoreCase)) try { File.Delete(old); } catch { } // still loaded somewhere
        return copy;
    }

    public static bool IsLoaded(Process p, string file)
    {
        try { p.Refresh(); return p.Modules.Cast<ProcessModule>().Any(m => m.ModuleName.Equals(Path.GetFileName(file), StringComparison.OrdinalIgnoreCase)); }
        catch { return false; }
    }

    public static bool Inject(Process p)
    {
        if (!File.Exists(DllPath)) { Console.WriteLine($"in-game module: {DllPath} not built, skipping"); return false; }
        GcSites.Write(AppContext.BaseDirectory);
        var dll = BuildCopy();
        if (IsLoaded(p, dll)) { Console.WriteLine("in-game module: this build is already loaded"); return true; }
        var h = OpenProcess(0x0002 | 0x0008 | 0x0010 | 0x0020 | 0x0400 | 0x00100000 /* SYNCHRONIZE */, false, p.Id);
        if (h == IntPtr.Zero) { Console.WriteLine($"in-game module: OpenProcess failed ({Marshal.GetLastWin32Error()})"); return false; }
        try
        {
            bool ok = LoadInto(h, dll) || IsLoaded(p, dll);
            Console.WriteLine(ok ? "in-game module loaded (log: gthruster64-dll.log next to gthruster64.exe)" : "in-game module: LoadLibrary failed in the game");
            return ok;
        }
        finally { CloseHandle(h); }
    }

    /// <summary>LoadLibraryW(dll) on a new thread in the process; true when it returned a module.</summary>
    static bool LoadInto(IntPtr h, string dll)
    {
        var path = Encoding.Unicode.GetBytes(dll + "\0");
        var mem = VirtualAllocEx(h, IntPtr.Zero, (IntPtr)path.Length, 0x3000, 0x04);
        if (mem == IntPtr.Zero || !WriteProcessMemory(h, mem, path, (IntPtr)path.Length, out _)) return false;
        var loadLib = GetProcAddress(GetModuleHandleW("kernel32.dll"), "LoadLibraryW");
        var t = CreateRemoteThread(h, IntPtr.Zero, IntPtr.Zero, loadLib, mem, 0, out _);
        if (t == IntPtr.Zero) { Console.WriteLine($"in-game module: CreateRemoteThread failed ({Marshal.GetLastWin32Error()})"); return false; }
        // In a process started suspended this thread also runs the loader's process initialisation (the exe's
        // imports) before LoadLibraryW. It reads the path, so it is waited for as long as the process lives.
        const uint Timeout = 0x102, ThreadEnded = 1;
        IntPtr[] ends = [h, t];
        var ended = WaitForMultipleObjects(ends.Length, ends, false, 30000);
        if (ended == Timeout)
        {
            Console.WriteLine("in-game module: still loading after 30 s, waiting for it");
            ended = WaitForMultipleObjects(ends.Length, ends, false, -1);
        }
        uint code = 0; // the low 32 bits of the HMODULE
        bool loaded = ended == ThreadEnded && GetExitCodeThread(t, out code) && code != 0;
        CloseHandle(t);
        VirtualFreeEx(h, mem, IntPtr.Zero, 0x8000);
        return loaded;
    }

    /// <summary>Folder of the Garry's Mod install: Steam's library folders, then the default.</summary>
    public static string GameDir()
    {
        var roots = new List<string>();
        var steam = Microsoft.Win32.Registry.GetValue(@"HKEY_CURRENT_USER\Software\Valve\Steam", "SteamPath", null) as string;
        if (steam != null)
        {
            roots.Add(steam);
            var vdf = Path.Combine(steam, "steamapps", "libraryfolders.vdf");
            if (File.Exists(vdf))
                foreach (System.Text.RegularExpressions.Match m in System.Text.RegularExpressions.Regex.Matches(File.ReadAllText(vdf), "\"path\"\\s+\"([^\"]+)\""))
                    roots.Add(m.Groups[1].Value.Replace(@"\\", @"\"));
        }
        roots.Add(@"C:\Program Files (x86)\Steam");
        foreach (var r in roots)
        {
            var dir = Path.GetFullPath(Path.Combine(r, "steamapps", "common", "GarrysMod"));
            if (File.Exists(Path.Combine(dir, "gmod_win64.exe"))) return dir;
        }
        return null;
    }

    /// <summary>
    /// Starts the game with the module loaded before any game code runs. A release does it
    /// through the launcher beside it, which checks the files and the game build (safe mode). The
    /// developer folder, where build.cmd puts a launcher too, has no list of tested builds: that
    /// launcher would start every game in safe mode, so the tool starts the game itself. The process is
    /// created suspended, the module is loaded into it, then its main thread starts. This is
    /// what lua_vm=1 needs (the VM swap goes in when lua_shared.dll loads, before GMod creates
    /// a Lua state). Steam must be running; steam_appid.txt in the game folder keeps the game
    /// in this process instead of relaunching through Steam.
    /// </summary>
    public static int Launch(IEnumerable<string> gameArgs)
    {
        if (FindGame() is Process running) { Console.WriteLine($"Garry's Mod is already running (pid {running.Id}): close it first, or use inject."); return 2; }
        if (!File.Exists(DllPath)) { Console.WriteLine($"in-game module: {DllPath} not built"); return 2; }
        var dir = GameDir();
        if (dir == null) { Console.WriteLine("Garry's Mod (gmod_win64.exe) not found in the Steam library folders."); return 2; }
        var launcher = Path.Combine(AppContext.BaseDirectory, "gthruster64-launcher.exe");
        if (File.Exists(launcher) && File.Exists(Path.Combine(AppContext.BaseDirectory, "tested-builds.txt")))
            return LaunchThroughLauncher(launcher, Path.Combine(dir, "gmod_win64.exe"), gameArgs);
        GcSites.Write(AppContext.BaseDirectory);
        var dll = BuildCopy();
        var exe = Path.Combine(dir, "gmod_win64.exe");
        var cmd = new StringBuilder($"\"{exe}\"");
        foreach (var a in gameArgs) cmd.Append(' ').Append(a.Contains(' ') ? $"\"{a}\"" : a);
        var si = new STARTUPINFO { cb = Marshal.SizeOf<STARTUPINFO>() };
        if (!CreateProcessW(exe, cmd, IntPtr.Zero, IntPtr.Zero, false, 0x4 /* CREATE_SUSPENDED */, IntPtr.Zero, dir, ref si, out var pi))
        { Console.WriteLine($"CreateProcess failed ({Marshal.GetLastWin32Error()})"); return 2; }
        try
        {
            bool ok = LoadInto(pi.hProcess, dll);
            Console.WriteLine(ok ? $"started Garry's Mod (pid {pi.dwProcessId}) with the in-game module loaded first (log: gthruster64-dll.log)"
                                 : $"started Garry's Mod (pid {pi.dwProcessId}); the module did not load, so it runs without it");
            ResumeThread(pi.hThread);
            return ok ? 0 : 2;
        }
        finally { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    }

    static int LaunchThroughLauncher(string launcher, string exe, IEnumerable<string> gameArgs)
    {
        var start = new ProcessStartInfo(launcher) { UseShellExecute = false, WorkingDirectory = AppContext.BaseDirectory };
        start.ArgumentList.Add(exe);
        foreach (var a in gameArgs) start.ArgumentList.Add(a);
        start.Environment["GT64_LAUNCH"] = "on"; // no window and no overlay
        using var started = Process.Start(start);
        Console.WriteLine("the launcher starts Garry's Mod with the in-game module (logs: launcher.log, gthruster64-dll.log)");
        return 0;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFO
    {
        public int cb; public string lpReserved, lpDesktop, lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }
    [StructLayout(LayoutKind.Sequential)] struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateProcessW(string app, StringBuilder cmd, IntPtr pa, IntPtr ta, bool inherit, int flags, IntPtr env, string dir, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("kernel32.dll")] static extern int ResumeThread(IntPtr h);

    /// <summary>Tells the module to run the LuaJIT profiler (only while recording).</summary>
    public static void SetProfiling(bool on)
    {
        // The module creates the event; opening it from here is enough. If the module
        // isn't loaded there is nothing to tell.
        try
        {
            if (!EventWaitHandle.TryOpenExisting(ProfileEvent, out var ev)) return;
            using (ev) { if (on) ev.Set(); else ev.Reset(); }
        }
        catch { }
    }

    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr OpenProcess(int access, bool inherit, int pid);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr VirtualAllocEx(IntPtr h, IntPtr addr, IntPtr size, int type, int protect);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool VirtualFreeEx(IntPtr h, IntPtr addr, IntPtr size, int type);
    [DllImport("kernel32.dll", SetLastError = true)] static extern bool WriteProcessMemory(IntPtr h, IntPtr addr, byte[] buf, IntPtr size, out IntPtr written);
    [DllImport("kernel32.dll", SetLastError = true)] static extern IntPtr CreateRemoteThread(IntPtr h, IntPtr attr, IntPtr stack, IntPtr start, IntPtr param, int flags, out int tid);
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr GetModuleHandleW(string name);
    [DllImport("kernel32.dll", CharSet = CharSet.Ansi)] static extern IntPtr GetProcAddress(IntPtr mod, string name);
    [DllImport("kernel32.dll")] static extern uint WaitForMultipleObjects(int count, IntPtr[] handles, bool all, int ms);
    [DllImport("kernel32.dll")] static extern bool GetExitCodeThread(IntPtr h, out uint code);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
}
