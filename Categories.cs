namespace GThruster64;

static class Cat
{
    // CPU time on the main thread, by the first non-system module on the stack.
    public static readonly string[] Cpu =
    {
        "Lua (interpreter)", "Lua (JIT code)", "Game (client.dll)", "Engine", "Rendering",
        "GPU driver", "Physics", "Audio", "UI / HTML", "Kernel", "System", "Other", "Unsampled",
    };
    public const int Lua = 0, LuaJit = 1, Game = 2, Engine = 3, Render = 4, Driver = 5, Physics = 6,
        Audio = 7, Ui = 8, Kernel = 9, System = 10, Other = 11, Unsampled = 12;

    // Time the main thread was off the CPU, by why.
    public static readonly string[] Wait =
    {
        "Wait: GPU / driver", "Wait: render thread", "Wait: sleep / fps cap", "Wait: file / disk IO",
        "Wait: preempted", "Wait: other thread", "Wait: other",
    };
    public const int WGpu = 0, WRender = 1, WSleep = 2, WFile = 3, WPreempt = 4, WSync = 5, WOther = 6;

    static readonly HashSet<string> engine = new()
    {
        "engine", "tier0", "vstdlib", "datacache", "filesystem_stdio", "mdllib", "scenefilecache",
        "soundemittersystem", "launcher", "inputsystem", "steam_api64", "gameanalytics", "unicode",
        "gmod", "gmod_win64", "steamclient64", "tier0_s64",
    };
    static readonly HashSet<string> render = new()
    {
        "materialsystem", "shaderapidx9", "studiorender", "vguimatsurface", "d3d9", "d3d9on12", "dxgi",
        "d3d11", "d3d12", "d3d12core", "dxcore", "d3d10warp", "dxvk_d3d9",
    };
    static readonly HashSet<string> ui = new() { "vgui2", "gameui", "serverbrowser", "html_chromium", "html_stub", "libcef", "chrome_elf", "awesomium", "awesomium_process" };
    static readonly HashSet<string> audio = new() { "soundsystem", "bass", "gmod_audio", "audioses", "mmdevapi", "dsound", "xaudio2_9", "xaudio2_8", "audiokse" };
    static readonly HashSet<string> sys = new()
    {
        "ntdll", "kernelbase", "kernel32", "ucrtbase", "win32u", "user32", "gdi32", "gdi32full", "combase",
        "rpcrt4", "advapi32", "sechost", "ws2_32", "msvcrt", "bcrypt", "cfgmgr32", "msvcp_win", "kernel.appcore",
    };

    public static int ForModule(string mod, string path)
    {
        if (string.IsNullOrEmpty(mod)) return LuaJit;
        if (mod == "lua_shared") return Lua;
        if (mod == "client" || mod == "server" || mod == "client_win64") return Game;
        if (mod.StartsWith("stdshader") || mod.StartsWith("d3dx9") || mod.StartsWith("d3dcompiler") || render.Contains(mod)) return Render;
        if (mod == "vphysics") return Physics;
        if (mod.StartsWith("vaudio") || audio.Contains(mod)) return Audio;
        if (ui.Contains(mod)) return Ui;
        if (IsDriver(mod)) return Driver;
        if (engine.Contains(mod)) return Engine;
        if (sys.Contains(mod) || mod.StartsWith("msvcp") || mod.StartsWith("vcruntime") || mod.StartsWith("api-ms-")) return System;
        if (mod == "ntoskrnl" || mod == "hal" || mod.StartsWith("win32k") ||
            (path != null && path.EndsWith(".sys", StringComparison.OrdinalIgnoreCase))) return Kernel;
        return Other;
    }

    public static bool IsDriver(string mod) =>
        (mod.StartsWith("nv") && (mod.Contains("um") || mod.Contains("wgf") || mod.Contains("d3d") || mod.Contains("gpucomp") || mod.Contains("ldumd"))) ||
        mod.StartsWith("aticfx") || mod.StartsWith("atiumd") || mod.StartsWith("atidxx") || mod.StartsWith("amdxc") ||
        mod.StartsWith("amdxx") || mod.StartsWith("igd") || mod.StartsWith("igc");

    public static bool Passthrough(int cat) => cat == System || cat == Kernel;
}
