# GMod materialsystem.dll: the ConVar and ConCommand census

Every console variable and command the stock `materialsystem.dll` registers, recovered offline from the
binary (REA with a small PE and x64 decoding script, no game run). The stock build is the one in
`docs/gmod-materialsystem.md` (sha256 `2f26f006...e6e788`, 1,121,968 bytes, image base 0x180000000).
The replacement DLL (`docs/materialsystem-rewrite.md`) must register the same names, defaults and flags, so
that configs, `autoexec`, launch options and Lua `GetConVar` keep working.

Totals: **77 statically registered objects, 65 ConVars and 12 ConCommands**, plus **66 names the DLL can create
at run time** from the dxsupport configuration (section 3).

## 1. How the list was made, and how completeness was checked

1. The ConVar, ConCommand, ConCommandBase and IConVar classes were found through their RTTI type descriptors.
   Their vtables are at 0x1800b9cc0 and 0x1800b9d58 (ConVar), 0x1800b9c50 (ConCommand) and 0x1800b9bf8
   (ConCommandBase).
2. A vtable pointer is stored only by constructors. Scanning the code for references to those vtables finds
   exactly six constructors besides the destructors: ConCommand (name, callback, help, flags, completion)
   0x18006efc0; ConCommand (name, ICommandCallback object) 0x18006f060; ConVar (name, default, flags, help)
   0x18006f0f0; ConVar with a change callback 0x18006f240; ConVar with min and max 0x18006f2c0; ConVar (name,
   default, flags) 0x18006f350. No pointer to any of the six is stored in the image, so they are only called
   directly.
3. Every `call` and `jmp` with a 32-bit displacement in `.text` was decoded. There are **78 call sites** of the
   six constructors: 45 + 14 + 7 + 5 + 4 + 3 (ConVar without help, ConVar with help, the ICommandCallback
   commands, ConCommand, ConVar with min and max, ConVar with callback). The arguments of each site (name,
   default string, flags, help, min and max, callback) were read from the instructions that set them up.
4. 77 of the 78 sites build an object with a constant name. 70 of them live in static initialisers, listed in the
   `.CRT$XCU` table at RVA 0xAD4C8 (104 entries). The 7 `ICommandCallback` commands are created in the
   CMaterialSystem constructor at 0x180015c80. The 78th site, 0x1800258d3 in function 0x180025700, builds a
   ConVar from a name read at run time: section 3.
5. Cross-checks. The destructor 0x18006f520 has 65 callers, one per ConVar. All name-like strings in the image
   (the prefixes `mat_`, `r_`, `cl_`, `dsp_`, `sv_`, `gl_`, `gpu_`, `gmod_`, `fx_`, `snd_`, `mem_`, `props_`,
   `tf_`: 123 strings) are either in the list below, in the dxsupport whitelist of section 3, or not a variable:
   `mat_showwatertextures` and `mat_texture_list` are looked up (read) from one function each and never
   registered; `r_N` and `tf_beta` are not variables.
6. Limits. A ConVar built by code that registers names from a table in a loop would not appear as a constant
   name; the 78-site count rules this out for every constructor call, and the only run-time name is the dxsupport
   one. Defaults and help are the strings the constructors receive. This is a static recovery; it was not compared against a console dump of a running game.

Flag values are the SDK's `iconvar.h` (0x10 HIDDEN, 0x80 ARCHIVE, 0x4000 CHEAT, 0x20000 DONTRECORD,
0x800000 MATERIAL_SYSTEM_THREAD). `RVA 0x...` is the address of the callback function in the stock image;
`ICommandCallback (member)` marks a command whose handler is a method of the material system object. An empty
help or default cell means the constructor was given none.

## 2. The 77 registered objects

| Name | Kind | Default | Flags | Help | Min / max | Callback | Constructor call at |
|---|---|---|---|---|---|---|---|
| `gmod_mcore_test` | ConVar | `0` | 0 | Toggle on experimental multicore rendering. If you find this, don't go around enabling it and then complaining about issues. |  |  | `0x180008cc8` |
| `gmod_unload_test` | ConVar | `0` | 0 | Unload materials and models on disconnect. Unstable. Use at your own risk. |  |  | `0x180008d08` |
| `gpu_level` | ConVar | `3` | 0x10 HIDDEN |  |  |  | `0x180008b4f` |
| `mat_aaquality` | ConVar | `0` | 0 |  |  |  | `0x180008d3c` |
| `mat_accelerate_adjust_exposure_down` | ConVar | `3.0` | 0x4000 CHEAT |  |  |  | `0x180009ccf` |
| `mat_antialias` | ConVar | `0` | 0 |  |  |  | `0x180008d7c` |
| `mat_bufferprimitives` | ConVar | `1` | 0 |  |  |  | `0x180008dbc` |
| `mat_bumpmap` | ConVar | `1` | 0 | Enable/Disable bumpmPPINF for A/B or perf testing/debugging. |  |  | `0x180008e08` |
| `mat_compressedtextures` | ConVar | `1` | 0 |  |  |  | `0x180008e3c` |
| `mat_debugalttab` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x180008e7f` |
| `mat_debugdepth` | ConVar | `0` | 0 |  |  |  | `0x180009f7c` |
| `mat_depthbias_decal` | ConVar | `-262144` | 0x4000 CHEAT |  |  |  | `0x180008ebf` |
| `mat_depthbias_normal` | ConVar | `0.0` | 0x4000 CHEAT |  |  |  | `0x180008eff` |
| `mat_depthbias_shadowmap` | ConVar | `0.0001` | 0 |  |  |  | `0x180008f3c` |
| `mat_diffuse` | ConVar | `1` | 0x4000 CHEAT |  |  |  | `0x180008f7f` |
| `mat_drawflat` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x180008fbf` |
| `mat_dumpmaterials` | ConCommand |  | 0 | <skip0refs> Dump all materials for debugging |  | RVA 0x25940 | `0x18000900b` |
| `mat_dumptextures` | ConCommand |  | 0 | Dump all textures for debugging |  | RVA 0x1A6D0 | `0x18000904b` |
| `mat_dxlevel` | ConVar | `0` | 0 |  |  |  | `0x18000907c` |
| `mat_fastnobump` | ConVar | `0` | 0x4000 CHEAT | Binds 1-texel normal map for quick internal testing. |  |  | `0x1800090cb` |
| `mat_fastspecular` | ConVar | `1` | 0 | Enable/Disable specularity for visual testing.  Will not reload materials and will not affect perf. |  |  | `0x180009108` |
| `mat_fillrate` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x18000913f` |
| `mat_filterlightmaps` | ConVar | `1` | 0 |  |  |  | `0x18000917c` |
| `mat_filtertextures` | ConVar | `1` | 0 |  |  |  | `0x1800091bc` |
| `mat_forceaniso` | ConVar | `1` | 0 |  |  |  | `0x1800091fc` |
| `mat_forcehardwaresync` | ConVar | `1` | 0 |  |  |  | `0x18000923c` |
| `mat_forcemanagedtextureintohardware` | ConVar | `1` | 0 |  |  |  | `0x18000927c` |
| `mat_fullbright` | ConVar | `0` | 0x4000 CHEAT | Disable all lighting. |  |  | `0x1800092cb` |
| `mat_hdr_enabled` | ConCommand |  | 0 | Report if HDR is enabled for debugging |  | RVA 0x25980 | `0x18000930b` |
| `mat_hdr_manual_tonemap_rate` | ConVar | `1.0` | 0 |  |  |  | `0x180009d0c` |
| `mat_lightmap_pfms` | ConVar | `0` | 0x800000 MATERIAL_SYSTEM_THREAD | Outputs .pfm files containing lightmap data for each lightmap page when a level exits. |  |  | `0x180009c1b` |
| `mat_managedtextures` | ConVar | `1` | 0x80 ARCHIVE | If set, allows Direct3D to manage texture uploading at the cost of extra system memory |  | RVA 0x3C6B0 | `0x180009da7` |
| `mat_measurefillrate` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x18000933f` |
| `mat_mipmaptextures` | ConVar | `1` | 0 |  |  |  | `0x18000937c` |
| `mat_monitorgamma` | ConVar | `2.2` | 0x80 ARCHIVE | monitor gamma (typically 2.2 for CRT and 1.7 for LCD) | min 1.6 max 2.6 |  | `0x1800093f1` |
| `mat_monitorgamma_tv_enabled` | ConVar | `0` | 0x80 ARCHIVE |  |  |  | `0x18000943b` |
| `mat_monitorgamma_tv_exp` | ConVar | `2.5` | 0 |  | min 1 max 4 |  | `0x18000949e` |
| `mat_monitorgamma_tv_range_max` | ConVar | `255` | 0 |  |  |  | `0x1800094dc` |
| `mat_monitorgamma_tv_range_min` | ConVar | `16` | 0 |  |  |  | `0x18000951c` |
| `mat_morphstats` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x180009e8f` |
| `mat_motion_blur_enabled` | ConVar | `1` | 0 |  |  |  | `0x18000955c` |
| `mat_normalmaps` | ConVar | `0` | 0x4000 CHEAT | Display raw normal maps (bumpmaps) on all surfaces that have them. |  |  | `0x1800095ab` |
| `mat_picmip` | ConVar | `0` | 0 |  | min -10 max 20 |  | `0x18000960e` |
| `mat_proxy` | ConVar | `0` | 0x4000 CHEAT |  |  | RVA 0x1E830 | `0x180009667` |
| `mat_queue_mode` | ConVar | `-1` | 0x80 ARCHIVE | The queue/thread mode the material system should use: -1=default, 0=synchronous single thread, 2=queued multithreaded |  |  | `0x1800096ab` |
| `mat_queue_report` | ConVar | `0` | 0 | Report thread stalls.  Positive number will filter by stalls >= time in ms.  -1 reports all locks. |  |  | `0x1800096e8` |
| `mat_reducefillrate` | ConVar | `0` | 0 |  |  |  | `0x18000971c` |
| `mat_reduceparticles` | ConVar | `0` | 0 |  |  |  | `0x180008b8c` |
| `mat_reloadallmaterials` | ConCommand |  | 0x4000 CHEAT | Reloads all materials |  | ICommandCallback (member) | `0x180015e4f` |
| `mat_reloadmaterial` | ConCommand |  | 0 | Reloads a single material |  | ICommandCallback (member) | `0x180015eb7` |
| `mat_reloadtexture` | ConCommand |  | 0 | Reloads a single texture |  | ICommandCallback (member) | `0x180015f8a` |
| `mat_reloadtextures` | ConCommand |  | 0x4000 CHEAT | Reloads all textures |  | ICommandCallback (member) | `0x180015f22` |
| `mat_report_queue_status` | ConVar | `0` | 0x800000 MATERIAL_SYSTEM_THREAD |  |  |  | `0x180009c4f` |
| `mat_reporthwmorphmemory` | ConCommand |  | 0x4000 CHEAT | Reports the amount of size in bytes taken up by hardware morph textures. |  | RVA 0x47210 | `0x180009ee1` |
| `mat_requires_rt_alloc_first` | ConVar | `0` | 0x10 HIDDEN |  |  |  | `0x18000975f` |
| `mat_reversedepth` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x18000979f` |
| `mat_showenvmapmask` | ConVar | `0` | 0 |  |  |  | `0x180009fbc` |
| `mat_showlowresimage` | ConVar | `0` | 0x4000 CHEAT |  |  |  | `0x1800097df` |
| `mat_showmaterials` | ConCommand |  | 0 | Show materials. |  | ICommandCallback (member) | `0x180015cff` |
| `mat_showmaterialsverbose` | ConCommand |  | 0 | Show materials (verbose version). |  | ICommandCallback (member) | `0x180015d7c` |
| `mat_showmiplevels` | ConVar | `0` | 0x4000 CHEAT | color-code miplevels 2: normalmaps, 1: everything else |  | RVA 0x259C0 | `0x180009837` |
| `mat_showtextures` | ConCommand |  | 0 | Show used textures. |  | ICommandCallback (member) | `0x180015de4` |
| `mat_slopescaledepthbias_decal` | ConVar | `-0.5` | 0x4000 CHEAT |  |  |  | `0x18000986f` |
| `mat_slopescaledepthbias_normal` | ConVar | `0.0` | 0x4000 CHEAT |  |  |  | `0x1800098af` |
| `mat_slopescaledepthbias_shadowmap` | ConVar | `2` | 0 |  |  |  | `0x1800098ec` |
| `mat_softwarelighting` | ConVar | `0` | 0 |  |  |  | `0x18000992c` |
| `mat_specular` | ConVar | `1` | 0 | Enable/Disable specularity for perf testing.  Will cause a material reload upon change. |  |  | `0x180009978` |
| `mat_supportflashlight` | ConVar | `-1` | 0 | 0 - do not support flashlight (don't load flashlight shader combos), 1 - flashlight is supported |  |  | `0x1800099b8` |
| `mat_texture_list_txlod_sync` | ConCommand |  | 0x20000 DONTRECORD | 'reset' - resets all run-time changes to LOD overrides, 'save' - saves all changes to material content files |  | RVA 0x41500 | `0x180009df1` |
| `mat_tonemap_algorithm` | ConVar | `1` | 0x4000 CHEAT | 0 = Original Algorithm 1 = New Algorithm |  |  | `0x180009d5b` |
| `mat_tonemapping_occlusion_use_stencil` | ConVar | `0` | 0 |  |  |  | `0x1800099ec` |
| `mat_trilinear` | ConVar | `0` | 0 |  |  |  | `0x180009a2c` |
| `mat_vsync` | ConVar | `0` | 0 | Force sync to vertical retrace | min 0 max 1 |  | `0x180009a99` |
| `r_flashlightdepthtexture` | ConVar | `1` | 0 |  |  |  | `0x180009acc` |
| `r_shadowrendertotexture` | ConVar | `0` | 0 |  |  |  | `0x180009b0c` |
| `r_waterforceexpensive` | ConVar | `0` | 0x80 ARCHIVE |  |  |  | `0x180009b4f` |
| `r_waterforcereflectentities` | ConVar | `0` | 0 |  |  |  | `0x180009b8c` |

## 3. Variables created at run time from dxsupport

Function 0x180025700 applies the "config" section of the dxsupport KeyValues files. For each key `convar.<name>`
whose name is in a fixed whitelist at 0x1800db100 it looks the name up with `ICvar::FindVar` (vtable slot
0x68). If the engine has no such variable the DLL creates one with `new ConVar(name, value, 0)` (flags 0, no
help); if there is one, it sets its value; a name outside the whitelist is reported as
` Bad convar found in dxsupport - <name>`. The whitelist (66 names):

`cl_detaildist`, `cl_detailfade`, `cl_ejectbrass`, `dsp_off`, `dsp_slow_cpu`, `mat_antialias`, `mat_aaquality`, `mat_bumpmap`, `mat_colorcorrection`, `mat_depthbias_decal`, `mat_depthbias_normal`, `mat_disable_ps_patch`, `mat_forceaniso`, `mat_forcehardwaresync`, `mat_forcemanagedtextureintohardware`, `mat_hdr_level`, `mat_picmip`, `mat_reducefillrate`, `mat_reduceparticles`, `mat_slopescaledepthbias_decal`, `mat_slopescaledepthbias_normal`, `mat_softwarelighting`, `mat_specular`, `mat_trilinear`, `mat_vsync`, `r_VehicleViewDampen`, `r_dopixelvisibility`, `r_drawdetailprops`, `r_drawflecks`, `r_drawmodeldecals`, `r_dynamic`, `r_lightcache_zbuffercache`, `r_fastzreject`, `r_overlayfademax`, `r_overlayfademin`, `r_rootlod`, `r_screenfademaxsize`, `r_screenfademinsize`, `r_shadowrendertotexture`, `r_shadows`, `r_waterforceexpensive`, `r_waterforcereflectentities`, `sv_alternateticks`, `mat_dxlevel`, `mat_fallbackEyeRefract20`, `r_shader_srgb`, `mat_motion_blur_enabled`, `r_flashlightdepthtexture`, `mat_disablehwmorph`, `r_portal_stencil_depth`, `cl_blobbyshadows`, `r_flex`, `r_drawropes`, `props_break_max_pieces`, `cl_ragdoll_fade_time`, `cl_ragdoll_forcefade`, `tf_impactwatertimeenable`, `fx_drawimpactdebris`, `fx_drawimpactdust`, `fx_drawmetalspark`, `mem_min_heapsize`, `mem_max_heapsize`, `mem_max_heapsize_dedicated`, `snd_spatialize_roundrobin`, `snd_cull_duplicates`, `cl_particle_retire_cost`

Most of these belong to the engine, the client or the sound system and exist already when this DLL runs, so only
the value is set. A replacement DLL must keep this function's behaviour: apply the value, create a plain ConVar
when the name is unknown, and print the same message for names outside the list.
