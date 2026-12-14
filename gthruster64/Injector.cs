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
        var path = Encoding.Unicode.GetBytes(dll + "\0");
        var h = OpenProcess(0x0002 | 0x0008 | 0x0010 | 0x0020 | 0x0400, false, p.Id);
        if (h == IntPtr.Zero) { Console.WriteLine($"in-game module: OpenProcess failed ({Marshal.GetLastWin32Error()})"); return false; }
        try
        {
            var mem = VirtualAllocEx(h, IntPtr.Zero, (IntPtr)path.Length, 0x3000, 0x04);
            if (mem == IntPtr.Zero || !WriteProcessMemory(h, mem, path, (IntPtr)path.Length, out _)) return false;
            var loadLib = GetProcAddress(GetModuleHandleW("kernel32.dll"), "LoadLibraryW");
            var t = CreateRemoteThread(h, IntPtr.Zero, IntPtr.Zero, loadLib, mem, 0, out _);
            if (t == IntPtr.Zero) { Console.WriteLine($"in-game module: CreateRemoteThread failed ({Marshal.GetLastWin32Error()})"); return false; }
            WaitForSingleObject(t, 10000);
            GetExitCodeThread(t, out var code);
            CloseHandle(t);
            VirtualFreeEx(h, mem, IntPtr.Zero, 0x8000);
            bool ok = code != 0 || IsLoaded(p, dll); // exit code is the low 32 bits of the HMODULE
            Console.WriteLine(ok ? "in-game module loaded (log: gthruster64-dll.log next to gthruster64.exe)" : "in-game module: LoadLibrary failed in the game");
            return ok;
        }
        finally { CloseHandle(h); }
    }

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
    [DllImport("kernel32.dll")] static extern int WaitForSingleObject(IntPtr h, int ms);
    [DllImport("kernel32.dll")] static extern bool GetExitCodeThread(IntPtr h, out uint code);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
}
