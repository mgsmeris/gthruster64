using Iced.Intel;

namespace GThruster64;

/// <summary>
/// Finds the call sites in lua_shared.dll that the in-game module re-routes through its
/// timing wrappers: every call to LuaJIT's atomic GC phase, to lj_str_resize and to
/// lj_gc_fullgc, plus every call made inside atomic (its sub-phases). Functions are
/// found from the code itself, not hard-coded addresses, so a game update that moves
/// them still works as long as the code keeps its shape. The module re-checks each
/// site's bytes before patching it.
/// </summary>
static class GcSites
{
    public const string FileName = "gthruster64-gc-sites.txt";

    public static bool Write(string dir)
    {
        try
        {
            var img = new PeImage(Re.FindDll("lua_shared"));
            var lines = Find(img);
            lines.AddRange(EngineSites());
            File.WriteAllLines(Path.Combine(dir, FileName), lines);
            Console.WriteLine($"in-game module: {lines.Count - 1} GC call sites to time");
            return true;
        }
        catch (Exception ex)
        {
            Console.WriteLine($"in-game module: GC timing off ({ex.Message})");
            try { File.Delete(Path.Combine(dir, FileName)); } catch { }
            return false;
        }
    }

    /// <summary>
    /// Engine hot spots found in the Dec 2026 captures ("module:site target label"). Fixed
    /// RVAs for this engine.dll build, checked here and again by the module before
    /// patching, so after a game update they are simply skipped.
    ///   sub_F6600: R_BuildWorldLists (BSP walk, ~10% of frame), called from
    ///              IVRenderView::BuildWorldLists (sub_EB9A0) at two spots
    ///   sub_F4AA0: recursive leaf walk of EnumerateLeavesInBox (sub_F0A30), ~5%
    /// client particle simulation (CParticleMgr::Simulate, sub_298A60; 1.66 ms/frame in VProf):
    ///   sub_297ED0 CParticleEffectBinding::SimulateParticles (old-style emitters, Lua's
    ///   ParticleEmitter), sub_432AA0 bbox, sub_298FC0 UpdateNewEffects, and the emitters'
    ///   virtual SimulateParticles / RenderParticles through their vtable slots ("vt:").
    /// </summary>
    static IEnumerable<string> EngineSites()
    {
        var sites = new (string module, bool slot, uint site, uint target, string label)[]
        {
            ("engine", false, 0xEB9F7, 0xF6600, "world lists"),
            ("engine", false, 0xEBA22, 0xF6600, "world lists (2)"),
            ("engine", false, 0xF0B3A, 0xF4AA0, "leaves in box"),
            // world shadow decals, engine CShadowMgr::RenderShadows (sub_150850): one
            // RenderShadowList (sub_150120) per queued shadow, and the steps inside it
            ("engine", false, 0x1508FB, 0x150120, "shadows: render list"),
            ("engine", false, 0x1503AF, 0x14C690, "shadows: generate render info"),
            ("engine", false, 0x15058C, 0x07FE90, "shadows: step 7FE90"),
            ("engine", false, 0x1505A0, 0x147240, "shadows: step 147240"),
            ("engine", false, 0x150603, 0x0D8980, "shadows: step D8980"),
            ("engine", false, 0x1507C9, 0x14F3D0, "shadows: step 14F3D0"),
            ("client", false, 0x298D53, 0x297ED0, "particles: old-style sim"),
            ("client", false, 0x298D0C, 0x432AA0, "particles: bbox"),
            ("client", false, 0x298F0E, 0x298FC0, "particles: new-style"),
            ("client", false, 0x298EF6, 0x298FC0, "particles: new-style (steps)"),
            // inside UpdateNewEffects (sub_298FC0), GMod's build: the virtual Update loop at
            // 2990C9 is not timed (indirect call); it is the remainder of "new-style".
            ("client", false, 0x299264, 0x294E70, "particles: early retire"),
            ("client", false, 0x299279, 0x293540, "particles: rebuild sim list"),
            ("client", false, 0x299293, 0x2292C0, "particles: dirty partition"),
            ("client", false, 0x299309, 0x296880, "particles: simulate (serial)"),
            ("client", false, 0x29935E, 0x297AC0, "particles: simulate (parallel)"),
            ("client", false, 0x299373, 0x29AE90, "particles: detect changes"),
            ("client", true, 0x67F3B0, 0x108A00, "lua emitter: simulate"),
            ("client", true, 0x67F3B8, 0x1082E0, "lua emitter: render"),
            ("client", true, 0x6DF4E8, 0x29A210, "simple emitter: simulate"),
            // asset loading (docs/loading-pipeline.md)
            ("materialsystem", false, 0x3D4A4, 0x3FD70, "load: texture (whole)"),
            ("materialsystem", false, 0x3FF07, 0x3ECF0, "load: texture file+process"),
            ("materialsystem", false, 0xFAD1, 0x10210, "load: material file (.vmt)"),
            // inside FindMaterialEx (1B880), names not in the dictionary: the .vmt read (found or
            // missing on disk) and the new material's precache (shader init, its textures)
            ("materialsystem", false, 0x1BAD5, 0x10210, "load: material .vmt read (find)"),
            ("materialsystem", true, 0xAE168, 0x11050, "load: material precache (shader, textures)"),
            ("datacache", false, 0x10F20, 0x10130, "load: model build (all types)"),
            ("datacache", false, 0x106C2, 0xB5E0, "load: model hardware build"),
            ("datacache", false, 0x101F7, 0xB280, "load: model vertex build"),
            ("datacache", false, 0xB765, 0x1EFB0, "load: vtx decompress"),
            ("datacache", false, 0xB485, 0x1EFB0, "load: vvd decompress"),
            ("studiorender", false, 0x636EC, 0x63100, "load: model materials"),
            ("studiorender", false, 0x6370B, 0x64940, "load: model meshes"),
            // inside the mesh build, per strip group (studiorender 64640). No timer may sit on
            // the per-vertex call at 63C8E: a large model makes it hundreds of thousands of times.
            ("studiorender", false, 0x64809, 0x63990, "load: mesh group (create+fill)"),
            ("materialsystem", true, 0xB0C90, 0x1E590, "material lock (render-thread wait)"),
            ("materialsystem", false, 0x3F3FB, 0x3C730, "load: texture convert"),
            ("materialsystem", false, 0x3FF45, 0x3B950, "load: texture create"),
            ("materialsystem", true, 0xB63A0, 0x3D440, "load: texture download+lock"),
            // file system, calls from other modules (IBaseFileSystem vtable of CFileSystem_Stdio)
            ("filesystem_stdio", true, 0xB3C80, 0x1EEE0, "file: open"),
            ("filesystem_stdio", true, 0xB3CC0, 0x14B80, "file: exists"),
            ("filesystem_stdio", true, 0xB3CD8, 0x19A40, "file: time"),
            ("filesystem_stdio", true, 0xB3CE0, 0x20C10, "file: read whole"),
        };
        // interface slots, resolved by the module at run time: (global holding the interface, slot)
        //   954680 slot 4: IEngineTrace::TraceRay (Lua particle collision, also every other client trace)
        //   954618 slot 1: the lighting lookup Lua particles with SetLighting do every frame
        var objects = new (uint global, uint slot, string label)[]
        {
            (0x954680, 4, "trace ray (all client)"),
            (0x954618, 1, "particle lighting (all)"),
        };
        bool clientMatches = false;
        var images = new Dictionary<string, PeImage>();
        foreach (var (module, slot, site, target, label) in sites)
        {
            if (!images.TryGetValue(module, out var img))
            {
                try { img = new PeImage(Re.FindDll(module)); } catch { continue; }
                images[module] = img;
            }
            var at = img.Image;
            if (slot)
            {
                // the image is mapped, but vtables hold absolute addresses: compare against the preferred base
                if (site + 8 > at.Length || BitConverter.ToUInt64(at, (int)site) != img.ImageBase + target) continue;
                yield return $"{module}:vt:{site:X} {target:X} {label}";
                continue;
            }
            if (site + 5 > at.Length || at[site] != 0xE8) continue;
            int rel = BitConverter.ToInt32(at, (int)site + 1);
            if (site + 5 + rel != target) continue;
            if (module == "client") clientMatches = true;
            yield return $"{module}:{site:X} {target:X} {label}";
        }
        if (clientMatches)   // same client.dll build as the RVAs above
            foreach (var (global, slot, label) in objects)
                yield return $"client:obj:{global:X} {slot:X} {label}";
    }

    static List<(uint site, uint target, Instruction ins)> Calls(PeImage img, uint fn)
    {
        var (b, e) = img.Bounds(fn);
        var list = new List<(uint, uint, Instruction)>();
        foreach (var ins in img.Decode(b, e))
            if (ins.FlowControl == FlowControl.Call && ins.Op0Kind == OpKind.NearBranch64 && ins.Length == 5)
                list.Add((img.Rva(ins.IP), img.Rva(ins.NearBranchTarget), ins));
        return list;
    }

    static List<string> Find(PeImage img)
    {
        uint luaGc = img.Exports.FirstOrDefault(kv => kv.Value == "lua_gc").Key;
        uint pushstring = img.Exports.FirstOrDefault(kv => kv.Value == "lua_pushstring").Key;
        if (luaGc == 0 || pushstring == 0) throw new Exception("lua_gc / lua_pushstring not exported");

        // lua_gc calls lj_gc_step and lj_gc_fullgc; lua_pushstring also calls lj_gc_step
        var gcCallees = Calls(img, luaGc).Select(c => c.target).Distinct().ToList();
        var pushCallees = Calls(img, pushstring).Select(c => c.target).ToHashSet();
        uint step = gcCallees.FirstOrDefault(pushCallees.Contains);
        uint full = gcCallees.FirstOrDefault(t => t != step);
        if (step == 0 || full == 0) throw new Exception("lj_gc_step / lj_gc_fullgc not recognized");

        // in lj_gc_step: atomic is the call followed by "gc.state = GCSsweepstring" (mov byte [r+31h],3),
        // lj_str_resize the call after "shr edx,1" (strmask >> 1)
        var stepCode = img.Decode(img.Bounds(step).begin, img.Bounds(step).end).ToList();
        uint atomic = 0, strResize = 0;
        for (int i = 0; i < stepCode.Count; i++)
        {
            var ins = stepCode[i];
            if (ins.FlowControl != FlowControl.Call || ins.Op0Kind != OpKind.NearBranch64) continue;
            var next = i + 1 < stepCode.Count ? stepCode[i + 1] : default;
            if (next.Mnemonic == Mnemonic.Mov && next.Op0Kind == OpKind.Memory && next.MemoryDisplacement64 == 0x31 &&
                next.Op1Kind == OpKind.Immediate8 && next.Immediate8 == 3)
                atomic = img.Rva(ins.NearBranchTarget);
            for (int k = Math.Max(0, i - 3); k < i; k++)
                if (stepCode[k].Mnemonic == Mnemonic.Shr && stepCode[k].Op0Register == Register.EDX)
                    strResize = img.Rva(ins.NearBranchTarget);
        }
        if (atomic == 0) throw new Exception("atomic GC phase not recognized");

        // lj_gc_fullgc is left out: finalizer errors unwind through it, and the thunk has no unwind data
        var targets = new Dictionary<uint, string> { [atomic] = "atomic" };
        if (strResize != 0) targets[strResize] = "string table resize";

        var sites = new List<string>();
        var seen = new HashSet<uint>();
        // every direct call to the targets, anywhere in the DLL
        for (int i = 0; i < img.FuncBegin.Length; i++)
        {
            if (i > 0 && img.FuncBegin[i] == img.FuncBegin[i - 1]) continue;
            foreach (var ins in img.Decode(img.FuncBegin[i], img.FuncEnd[i]))
                if (ins.FlowControl == FlowControl.Call && ins.Op0Kind == OpKind.NearBranch64 && ins.Length == 5 &&
                    targets.TryGetValue(img.Rva(ins.NearBranchTarget), out var label) && seen.Add(img.Rva(ins.IP)))
                    sites.Add($"{img.Rva(ins.IP):X} {img.Rva(ins.NearBranchTarget):X} {label}");
        }
        // the sub-phases inside atomic, numbered in call order
        int n = 0;
        foreach (var (site, target, _) in Calls(img, atomic))
            if (seen.Add(site)) sites.Add($"{site:X} {target:X} atomic.{++n:00} sub_{target:X}");

        var header = $"# lua_shared {new FileInfo(img.Path).Length} step={step:X} full={full:X} atomic={atomic:X} strresize={strResize:X}";
        return sites.Prepend(header).ToList();
    }

}
