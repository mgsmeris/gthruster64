<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo/logo-horizontal-dark.svg">
    <img src="assets/logo/logo-horizontal.svg" alt="gThruster64 logo: a thruster icon next to the gThruster64 name" width="460">
  </picture>
</p>

<p align="center">A performance mod for 64-bit Garry's Mod. Native C++, replacement engine DLLs, a Direct3D 12 renderer.</p>

# gthruster64

gthruster64 is a performance mod for the 64-bit Windows build of Garry's Mod. Steady frame times come first (fewer stutters, better 1% lows) and the average frame rate second. A game that runs at 90 FPS and hitches every few seconds feels worse than one that holds 70.

It is native C++ and comes in two layers. The first loads into the game at startup and makes the engine's own code cheaper from the inside. The second is my own version of five engine DLLs (file system, data cache, material system, shader API and model renderer) with a Direct3D 12 renderer behind them. Each piece has its own switch. There are no Lua scripts and no console commands to type, and nothing in the game's folders is changed: the replacement DLLs live in `GarrysMod\gthruster64\bin\win64`, and the game only loads them from there when you turn them on.

> [!IMPORTANT]
> gthruster64 changes the game's code in memory while it runs. Neither Valve nor Facepunch has reviewed or approved it. Read [Anti-cheat and multiplayer](#anti-cheat-and-multiplayer) before you join a server with it.

The document has two parts. [Part I](#part-i-user-guide) is for players: what it does, how to install it, how to use it. [Part II](#part-ii-technical-documentation) explains how it works inside, for C++ developers and the curious.

| Part I | Part II |
|---|---|
| [What it fixes](#what-it-fixes) | [Architecture](#architecture) |
| [What to expect](#what-to-expect) | [Getting into the process](#getting-into-the-process) |
| [Requirements](#requirements) | [Changing engine code safely](#changing-engine-code-safely) |
| [Anti-cheat and multiplayer](#anti-cheat-and-multiplayer) | [Lua: replacing the VM](#lua-replacing-the-vm) |
| [Installation](#installation) | [Threading](#threading) |
| [Using it](#using-it) | [Memory](#memory) |
| [Settings](#settings) | [Textures, models and loading](#textures-models-and-loading) |
| [Video options in the game](#video-options-in-the-game) | [CPU rewrites of hot functions](#cpu-rewrites-of-hot-functions) |
| [Measuring your own game](#measuring-your-own-game) | [Our own engine DLLs](#our-own-engine-dlls) |
| [Updating and uninstalling](#updating-and-uninstalling) | [Rendering and Direct3D 12](#rendering-and-direct3d-12) |
| [Troubleshooting](#troubleshooting) | [Profiling and diagnostics](#profiling-and-diagnostics) |
| [Questions](#questions), [known problems](#known-problems) | [Building](#building), [testing](#testing), [contributing](#contributing) |

---

# Part I: User guide

## What it fixes

Garry's Mod runs on Source, and Source does most of its work on one CPU thread, the *game thread*. Lua addons, animation, physics and preparing each frame for the graphics card all queue up there. On a busy server that thread is the limit, which is why a faster graphics card often changes nothing.

gthruster64 makes that thread's work cheaper, or moves it to cores that were sitting idle.

| You notice | A common cause | What gthruster64 does |
|---|---|---|
| Low FPS on servers with many addons | Lua that the game's older LuaJIT cannot compile | Runs Lua on a current LuaJIT that compiles more of it |
| Regular short hitches | Lua memory cleanup done in large chunks | Spreads the cleanup over many small steps |
| A stutter when a prop or car spawns | Model data written slowly into graphics memory | Prepares it in normal memory, then copies it once |
| A stutter when new textures appear, and long loads | Every texture loaded at full size up front | Loads large textures smaller first and sharpens the ones you see |
| CPU cores sitting idle | The engine limits itself to 3 worker threads | Adds workers and turns on the engine's render thread |
| "Not responding" while joining a server | The game ignores its window during long loading steps | Keeps the window and the loading screen alive |
| A long freeze, or a crash, after changing resolution or window mode | Direct3D 9 resets the graphics device and the game rebuilds everything on it | With the Direct3D 12 renderer on, only the picture buffers are resized |

## What to expect

It depends on your hardware, the map and the server's addons. **I have no overall "X% more FPS" figure, because I haven't published a controlled before-and-after comparison.** What exists are measurements of individual parts:

| Part | Before | After | Where it was measured |
|---|---|---|---|
| Filling a model mesh during spawns, per call | 0.52 to 0.57 ms | 0.17 to 0.20 ms | In game; the models differed between runs |
| Slowest single model build | 150 to 190 ms | 49 to 50 ms | Same sessions |
| Opening a file during a map load | 0.134 ms | 0.056 ms | In game, single player |
| Engine worker threads | 3 | 6 | In game, on the development PC |
| Allocating and freeing a 4 to 256 KB block, 8 threads | 39,451 ns | 736 ns | Offline benchmark |
| A typical `pairs()` hook loop in Lua | 22 to 23 ms | 8 to 9 ms | Offline benchmark |
| Frame looking over `rp_paralake_city_v6` from 5,000 units up, all DLLs and DirectX 12 on | 45.8 ms | 21.9 ms | In game, before and after the render-thread work of 20 December 2026 |

It can't do much when:

- **your graphics card is the limit**, for example at very high resolutions;
- **one addon does too much work.** Faster Lua is still Lua;
- **the server itself is slow.** gthruster64 runs on your PC only.

## Requirements

| | |
|---|---|
| Operating system | 64-bit Windows. Developed on Windows 11; other versions are untested |
| Game | Garry's Mod from Steam, with the 64-bit game (`gmod_win64.exe`) in its folder |
| Disk space | About 150 MB, including the spare copies used for repairs |
| For the DirectX 12 renderer and the engine DLLs | A graphics card and driver with Direct3D 12. Tested on an NVIDIA RTX 3060 only |

Each release is tied to the exact game version it was tested with. After a Garry's Mod update, gthruster64 starts in [safe mode](#after-a-garrys-mod-update) until a matching release exists.

Linux, macOS and the 32-bit game are not supported.

## Anti-cheat and multiplayer

gthruster64 loads a DLL into the game and changes engine code in memory. Cheats do the same things, and anti-cheat software may not be able to tell the difference.

- **VAC:** the risk has not been formally assessed. Nobody can promise you it is safe.
- **Server anti-cheats:** some servers run their own and may kick or ban you. Ask the staff first.
- **Antivirus:** a program that loads a DLL into another program can trigger a warning.

gthruster64 gives no gameplay advantage and makes no attempt to hide. If you don't want the risk, use it in single player and pick **Start without gThruster64** for everything else.

## Installation

1. Download `gthruster64-<version>.zip` from the repository's **Releases** page and unpack it anywhere outside the Garry's Mod folder.

   GitHub builds a release by itself whenever the version number in `release-version.txt` goes up on the main branch, so the newest release is the newest numbered build. Releases contain no debug symbols. You can also [build the package yourself](#building).
2. Close Steam completely (**Steam > Exit**). Steam writes its settings back when it exits, so the installer can only change them while it is closed.
3. Run `gthruster64-launcher.exe`. It finds Garry's Mod and copies its files to `GarrysMod\gthruster64`.
4. Choose **Yes** when it asks to set the launch option.
5. Start Steam and press **Play** as usual.

If Steam was still running, the installer puts the launch option on your clipboard instead. Paste it in Steam under **Garry's Mod > Properties > Launch Options**. It looks like this, with your own path:

```text
"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\gthruster64\gthruster64-launcher.exe" %command%
```

Launch options you already had are kept.

To check that it works, open the game's console. gthruster64 prints a banner that lists most of its parts as `[ ON  ]` or `[ off ]`.

## Using it

When you press Play, a small window shows for 3 seconds before the game starts:

| Button | What it does |
|---|---|
| **Start now** | Skips the countdown |
| **Settings** | Pauses the countdown and shows the feature switches |
| **Start without gThruster64** | Starts the normal game this time |

Closing the window also starts the normal game. If you do nothing, the game starts with gthruster64.

## Settings

The defaults are what I recommend, and most people never need to touch them. Use the **Settings** button, or edit `GarrysMod\gthruster64\gthruster-options.txt`, where `1` is on and `0` is off. Changes apply at the next start.

The Settings screen has its checkboxes grouped by the part of the game they change. Some set several keys at once; those keys are listed together. "Tested in game" means I have checked it in the running game. Everything else has only passed offline tests.

| Group | Checkbox | Keys | Default | Tested in game |
|---|---|---|---|---|
| Lua | LuaJIT 2.1 | `lua_vm` | On | Yes |
| | Faster ents.GetAll and traces | `ents_getall`, `trace_results` | On | Not yet |
| | Lighter script calls | `lua_c_calls` | On | Partly: not the polygon and field functions |
| | Lua garbage collection thread | `gc_worker` | Off | Not yet |
| Engine | More worker threads | `worker_pool` | On | Yes |
| | Reuse large memory blocks | `large_block_allocator` | On | Yes |
| | Lighter engine profiler | `fast_profiler` | On | Not yet |
| | Responsive loading screen | `loading_responsive`, `loading_bar` | On | Not yet |
| | New map loading | `engine_load`, `load_frames` | Off | Not yet |
| | New frame loop | `engine_frame`, `pass_jobs` | Off | Not yet |
| | Faster prop lighting on load | `prop_lighting_threads` | Off | Installs in game; the gain is not measured on its own |
| Files | File caching | `lookup_cache`, `loading_readahead`, `pack_cache`, `lua_files_ahead` | On | Partly: `lookup_cache` yes |
| | Use our filesystem_stdio.dll | `mod_filesystem` | Off | Yes, with the other DLLs |
| | Use our datacache.dll | `mod_datacache` | Off | Yes, with the other DLLs |
| Materials | Render thread | `render_thread` | On | Yes |
| | Faster textures and materials | `texture_lowres`, `material_cache`, `image_resize` | On | Partly: `texture_lowres` yes |
| | Use our materialsystem.dll | `mod_materialsystem` | Off | Yes, with the other DLLs |
| | Faster text drawing | `vgui_glyph_lookup` | Off | Installs in game; not measured |
| | Shorter freezes on new fonts | `vgui_font_cache` | On | Not yet |
| Renderer | DirectX 12 | `shaderapi_d3d12`, `mod_shaderapi` | Off | Yes, unfinished |
| | Finer mip levels | `gfx_mip_bias` | Off | Not yet |
| | Anti-aliasing | `gfx_aa` | Off | Not yet |
| | Better flashlight shadows | `gfx_shadow_res` | Off | Not yet |
| | Soft shadow edges | `gfx_soft_shadows` | Off | Not yet |
| | Ambient occlusion | `gfx_ssao` | Off | Not yet |
| | Film-style HDR | `gfx_hdr_tonemap` | Off | Not yet |
| | Less flicker far away | `gfx_reversed_z` | Off | Not yet |
| | HDR output | `gfx_hdr_output` | Off | Not yet |
| Models | Faster model building | `model_staging` | On | Yes |
| | Face animation on the GPU | `gfx_gpu_flex` | Off | Yes, with our studiorender.dll |
| | Use our studiorender.dll | `mod_studiorender` | Off | Yes, with the other DLLs |
| Game | Threaded animation | `threaded_bones`, `pose_buffers` | On | Partly: `threaded_bones` yes |
| | Faster lighting | `light_cache`, `light_styles`, `disp_shadows` | On | Partly: `light_cache` yes |
| | Faster dynamic lights | `light_marks` | On | Not yet |
| | Lighter server updates | `packet_delta_merge`, `packet_weapon_fields`, `packet_interp_time`, `packet_ammo_limits` | On | Not yet |
| | Reuse entity baselines | `packet_baseline_blocks` | Off | Not yet |
| | Faster physics math | `physics_isqrt` | On | Not yet |
| | Faster entity updates | `client_value_history`, `client_nearest_player` | On | Not yet |
| | Player model crash fix | `ik_lock_check` | On | Not yet |
| | Lighter addon mounts | `model_refresh` | Off | Installs in game; not measured |
| Reports | Extra log reports | `diag_jit`, `diag_file_opens`, `shadow_stats` | Off | They only write to the log, and slow the game |

The five "Use our ... .dll" switches and DirectX 12 are meant to be on together: then the game runs on my engine DLLs and the Direct3D 12 renderer. That combination is unfinished. Each DLL also refuses to load after a game update, see [after a Garry's Mod update](#after-a-garrys-mod-update). Most of the Renderer group can also be changed in the game itself, see [Video options in the game](#video-options-in-the-game).

<details>
<summary>Advanced switches that are only in the file</summary>

These refine another setting and do nothing while that setting is off.

| Key | Needs | Default | Effect |
|---|---|---|---|
| `jit_coverage` | `lua_vm` | 1 | Compiles more kinds of Garry's Mod Lua |
| `lua_pairs_order` | `lua_vm` | 1 | `pairs()` gives string keys in the same order as the game's own Lua, in every start |
| `gc_udata_move` | `lua_vm` | 1 | Keeps objects that need no cleanup step out of the collector's longest pause |
| `gc_pacing` | `lua_vm` | 1 | Does Lua cleanup in small, time-limited steps |
| `shaderapi_constant_reuse` | `shaderapi_d3d12` | 1 | Reuses shader constants that did not change |
| `shaderapi_depth_only_draws` | `shaderapi_d3d12` | 1 | Draws depth-only passes without a pixel shader |
| `shaderapi_warmup` | `shaderapi_d3d12` | 1 | Prepares pipelines while a map loads |
| `shaderapi_texture_heaps` | `shaderapi_d3d12` | 1 | Textures share large blocks of graphics memory (faster loading) |
| `gfx_aa_method` | `gfx_aa` | SMAA | The anti-aliasing method, by its name in the game's video options. Written by that page |
| `gfx_view_distance` | `shaderapi_d3d12` | 0 | Render distance: `0` the map's own, `1` to `5` at least 8,000 to 32,000 units, `6` as far as the map reaches. Written by the game's video options |
| `bone_pass_threads` | `pass_jobs`, `mod_datacache` | 1 | Bone setup uses up to eight threads instead of four |
| `render_wait_idle`, `render_queue_idle`, `async_server_idle` | `engine_frame` | 0 | Let more of the game thread's waits do idle work. Off, because those waits can run other queued jobs |

There is no separate anisotropic filtering switch any more. It follows the game's own **Filtering Mode** setting.

`async_models`, `d3d9_census` and the `render_d3d12*` keys are retired. The Settings screen always saves them as off.

</details>

<details>
<summary>Launcher settings (<code>launcher.cfg</code>)</summary>

| Key | Default | Effect |
|---|---|---|
| `show_window` | 1 | `0` starts the game without the 3-second window |
| `overlay` | 1 | `0` turns off the overlay and the F10 benchmark |
| `update_check` | 1 | `0` turns off update checks |
| `update_repo` | empty | The GitHub repository to check, as `owner/name`. Empty means no update checks |

</details>

## Video options in the game

With DirectX 12 and our material system on, the game's own **Video > Advanced** page gets a few extra rows. The stock layout stays; the new rows sit in its grid.

- **Anti-aliasing:** None, MSAA 2x, 4x and 8x, SMAA, TAA, CAS sharpening, DLAA, and FSR. Each entry has a coloured background that tells you roughly how heavy it is on the graphics card. DLAA only shows up on an NVIDIA card whose driver reports DLSS, and only in builds made with NVIDIA's DLSS SDK. The GitHub releases are not, so they have no DLAA. FSR runs at full resolution, so it only smooths edges and doesn't upscale. It isn't tied to one brand of card, but it needs a build made with AMD's FSR SDK, which the GitHub releases aren't either.
- **HDR output:** offered when Windows has HDR on for your monitor. The scene's highlights are stretched to the monitor's peak brightness, and the menus and HUD follow the SDR brightness slider in Windows' display settings, so they look the same as your desktop.
- **Render distance:** from the map's own distance up to as far as the map reaches. Above the default, props and entities stop fading out by distance. With our model renderer, far props drop to lower detail, props smaller than a pixel are skipped, and far decals and shadows smaller than about 4 pixels are not drawn. The map's fog and visibility rules still apply.
- **Finer mip levels, ambient occlusion, soft shadow edges, filmic HDR curve, reversed depth.** These are the same switches as in the launcher. Reversed depth needs a restart.

Choices are applied in game and saved to `gthruster-options.txt`, so the launcher shows the same state. Switching to DLAA or FSR no longer stalls the frame: TAA covers the first frames while the new method sets itself up on its own thread. Texture detail changes reload textures in the background and swap them in together. Changing the HDR level or shader detail still rebuilds materials, which costs about 0.1 s on a big map, once.

None of this has been checked in a long play session yet. Treat it as a preview.

## Measuring your own game

The overlay shows FPS, frame times and what the game is busy with. It needs windowed or borderless mode.

| Key | Action |
|---|---|
| **F6** | Hide or show the overlay |
| **F10** | Start a benchmark; press again to stop |

Results go to `GarrysMod\gthruster64\captures`. Open the `.html` file in a browser for the full report.

For a fair comparison with the normal game, run the scripted benchmark from a terminal in `GarrysMod\gthruster64`. It plays the same scenes with and without gthruster64 and writes one report:

```powershell
.\gthruster64.exe stress
```

When you compare runs, look at the 1% lows and the stutter count, not only the average FPS. Stutters barely move an average.

## Updating and uninstalling

**By hand:** unpack the new release and run its `gthruster64-launcher.exe`, as in the installation. Your settings are kept, and new options are added to your file.

**From the launcher:** if `update_repo` is set, the launcher looks for a newer release during the countdown. It always asks before it installs anything.

**Uninstalling:** close Steam, then run `GarrysMod\gthruster64\uninstall.cmd`. It removes the folder and the launcher's part of the launch option.

### After a Garry's Mod update

If the game's files differ from the version a release was tested with, gthruster64 starts in **safe mode**: every feature is off and the game runs normally. The launcher window tells you. Install a newer release to get the features back.

The engine DLLs have a second check of their own. Each carries the SHA-256 of the game's `engine.dll`, `client.dll` and the DLL it stands in for. If any of them differs, the game loads its own DLL and the log says why.

## Troubleshooting

| Problem | Try this |
|---|---|
| The launcher window never appears | Check that the launch option is still set in Steam, and that `show_window` is `1` |
| "Safe mode (features off)" | Garry's Mod was updated. Wait for a matching release |
| "The module is missing or damaged" | Antivirus software may have removed it. Restore the file or reinstall |
| The game crashes | Use **Start without gThruster64** to see whether the crash still happens. If it doesn't, turn features off in **Settings** until you find the one responsible |
| It crashes or looks wrong with DirectX 12 or one of our DLLs on | Turn off **DirectX 12** and the five **Use our ... .dll** boxes. They are unfinished |
| The overlay is not visible | Use windowed or borderless mode, and press F6 |
| Textures look soft for a moment | That's the low-resolution-first loading in **Faster textures and materials**. Turn it off if it bothers you |

When you report a problem, include your gthruster64 version and these files from `GarrysMod\gthruster64`:

- `gthruster64-dll.log`: what the module did in the game;
- `launcher.log`: what happened before the game started.

Read them before you post them. They can contain folder paths with your Windows user name.

## Questions

**Does Steam's "Verify integrity of game files" remove it?**
No. Verifying repairs the game's own files, and gthruster64 never changes those. Its DLLs are in `GarrysMod\gthruster64\bin\win64`, which Steam doesn't check.

**Do my addons still work?**
They should. The new Lua VM is tested against the original for matching behaviour, and `pairs()` visits string keys in the same order as the stock game. If an addon misbehaves anyway, turn off `lua_vm` and please report it.

**Will it help if I host a server?**
It's built for the game client, which covers single player and listen servers. Dedicated servers are not supported.

**Should I turn on DirectX 12 and the engine DLLs?**
Not for normal play yet. On my PC they run `rp_paralake_city_v6` correctly, flashlight and all, and a map load keeps the window responsive the whole way. They still have open bugs (see below), and I haven't measured the stock game at the same spots in the same session, so I can't give you a fair comparison yet.

The honest picture of where the time goes: after the game-thread work, big views on that map are now limited by the render thread, at about 3 µs per draw, most of it inside the stock shader DLL code. Source was designed to issue every draw from one thread, one after the other, so frame time grows with the draw count. The newest change records runs of draws on several threads (see [Parallel draw recording](#parallel-draw-recording)). It passes the offline tests. Whether it helps in game, and by how much, I don't know yet.

**What is planned?**

- Measure parallel draw recording in game, on the street and city views of `rp_paralake_city_v6`.
- Cheaper far content for the render distance setting: impostors for far props and more culling, judged on a big city view.
- The map load rebuilt to run on worker threads (`engine_load`, built but not tested in game).
- Faster map and server loading in general, after the frame-rate work.
- A replacement for the physics DLL is studied and designed, but parked.

## Known problems

These apply with our engine DLLs and DirectX 12 on. With them off, none of them do.

- Hardware morph accumulation (some face and body morphs) hasn't been seen working in game. One shader path reads its weights from constants past the 256 the renderer has.
- Fonts that exist only inside a workshop `.gma` failed to load. A fix is in, not yet seen in game.
- Several older fixes passed offline tests but still wait for an in-game check: menu sounds with our data cache, grey materials on a few models, the loading bar.
- Displacement shadows in the 3D skybox cost about 0.5 ms a frame on `rp_paralake_city_v6`.
- Big views are render-thread bound, see the question above.
- Each release only works with the game build it was tested on. After a Garry's Mod update the game uses its own DLLs until a new release is made.

Fixed and confirmed in game since the last README: the 15-second "not responding" during map loads with our DLLs, "Too many vertex format changes in frame", the flashlight, decals and blood effects, and the profiler and telemetry being blind under our material system.

---

# Part II: Technical documentation

This part assumes you know C++ and have a rough idea of how a game engine works. Each section starts with the short version.

Addresses such as `engine+22BF70` are RVAs (offsets from the module's load address) in the game build of 5 December 2026. They are only valid for that build.

## Architecture

gthruster64 is made of these programs and DLLs:

| Component | Language | Role | Source |
|---|---|---|---|
| `gthruster64-launcher.exe` | C++20, Win32 | Installs, checks files, starts the game, updates | [native/launcher/](native/launcher/) |
| `gthruster64-ingame.dll` | C++20, C++17, MASM | The patches inside the game, the redirect loader, in-game measurement | [native/](native/) |
| `gthruster64_core.dll` | C++20 | Shared by the others: job scheduler, log writer on its own thread, frame profiler | [native/core/](native/core/) |
| `g64render.dll` | C++20 | The Direct3D 12 renderer: shader API, material system, textures, model drawing | [native/sa12/](native/sa12/), [native/matsys/](native/matsys/), [native/render/](native/render/), [native/sr/](native/sr/) |
| `g64stream.dll` | C++20 | Background file reads and decoding for the file system and the data cache | [native/stream/](native/stream/) |
| `g64dlaa.dll` | C++20 | DLAA through NVIDIA's NGX SDK. Only built where the DLSS SDK is present | [native/dlaa/](native/dlaa/) |
| `g64fsr.dll` | C++20 | FSR at native resolution through AMD's FSR SDK. Only built where that SDK is present | [native/fsr/](native/fsr/) |
| `materialsystem.dll`, `shaderapidx9.dll`, `studiorender.dll`, `datacache.dll`, `filesystem_stdio.dll` | C++20 | My versions of the engine DLLs, under the game's own names. The first three are thin fronts over `g64render.dll` | [native/matsys/](native/matsys/), [native/sa12/](native/sa12/), [native/sr/](native/sr/), [native/dc/](native/dc/), [native/fs/](native/fs/) |
| `gthruster64.exe` | C#, .NET 10 | Overlay, benchmarks, reports, development tools | [the repository root](gthruster64.csproj) |

```mermaid
flowchart LR
    Steam -->|"%command%"| Launcher[gthruster64-launcher.exe]
    Launcher -->|starts suspended, loads DLL| Game

    subgraph Game["gmod_win64.exe"]
        Module[gthruster64-ingame.dll]
        Lua[lua_shared]
        Engine[engine / client]
        Mat[materialsystem / studiorender]
        Base[tier0 / vstdlib / filesystem_stdio / vphysics]
        Module --> Lua
        Module --> Engine
        Module --> Mat
        Module --> Base
    end

    Module -->|shared memory| Tool[gthruster64.exe]
    Launcher -->|starts| Tool
```

Source is split into DLLs that find each other through versioned interfaces (`CreateInterface` and names such as `ShaderApi030`). Those boundaries, plus exports and vtables, are the obvious places to attach. Where the slow part sits inside a function, the module patches the function itself.

| Game module | What gthruster64 attaches to |
|---|---|
| `lua_shared.dll` | The exported Lua API, `CLuaInterface::FindAndRunScript` |
| `client.dll` | Bone setup, `ents.GetAll`, trace result tables |
| `engine.dll` | Light cache, displacement shadows, static prop lighting, the load-step log, the frame limiter |
| `materialsystem.dll` | Queued rendering, material lookup, texture loading |
| `studiorender.dll` | Vertex buffer fills during model builds |
| `shaderapidx9.dll` | Its factory, for the Direct3D 12 renderer (only without our own DLLs) |
| `filesystem_stdio.dll` | File lookups, reads, and unpacking of map files |
| `tier0.dll`, `vstdlib.dll`, `vphysics.dll` | Allocator, job pool, inverse square root |

### Why the game thread matters

One listen-server session on 13 December 2026 averaged 29.9 ms per frame on the game thread, while `SwapBuffers` took 0.4 ms. The CPU was the limit. Some of that time, partly nested:

| Work on the game thread | ms per frame |
|---|---|
| View rendering | 13.6 |
| of which static props | 5.1 |
| VGUI simulation, including its Lua | 3.1 |
| Server | 2.2 |
| Physics | 1.8 |

That table shaped the whole project: shrink the work on that thread, or move it elsewhere when that is provably safe.

Patching one function at a time only goes so far, because the engine's design stays the same underneath. That's why the newer work replaces whole engine DLLs, see [Our own engine DLLs](#our-own-engine-dlls). Once the game thread got cheaper, the bottleneck in big views moved to the render thread, which is where the current work is.

## Getting into the process

**In short:** the launcher starts the game paused, loads the DLL before any game code runs, then lets it continue.

```mermaid
sequenceDiagram
    participant S as Steam
    participant L as Launcher
    participant G as gmod_win64.exe
    participant M as Module
    S->>L: launch option with %command%
    L->>L: check own files (SHA-256), repair from pristine\
    L->>G: CreateProcessW(CREATE_SUSPENDED)
    L->>G: remote thread runs LoadLibraryW(module)
    G->>M: DllMain arms the loader notifications
    L->>G: ResumeThread
    G->>M: lua_shared.dll mapped: swap the Lua VM
    G->>M: shaderapidx9.dll mapped: redirect its factory (if enabled)
    G->>M: first lua_pcall: install the game-thread patches
```

Loading early is required. A `lua_State` can't move between two virtual machines, so the Lua swap has to happen before the game creates its first one. The module registers with `LdrRegisterDllNotification`, which reports a DLL when it is mapped but not yet initialised.

Installation then happens in three stages:

1. `DllMain` arms the notifications and opens the telemetry block.
2. The module's own thread (`Main` in [gthruster64_dll.cpp](native/gthruster64_dll.cpp)) installs what can go in early: the allocator, the file cache and the loading features.
3. The game thread installs the remaining engine patches inside the first `lua_pcall`. Garry's Mod calls `lua_pcall` for every hook it runs, which makes it a dependable place to run work on the right thread. With the new Lua VM, its `lua_pcall` calls the module directly. On the stock VM, [thunk.asm](native/thunk.asm) intercepts the function and preserves every volatile register, so callers see no difference.

On shutdown every module is unpatched once, in order, so nothing is left pointing into a DLL that is about to unload.

## Changing engine code safely

**In short:** every patch checks that it's looking at the exact code it was written for, and leaves the game alone if it isn't.

The module uses the least invasive technique that does the job:

| Technique | What changes | Used by |
|---|---|---|
| Vtable slot swap | One pointer | `lookup_cache`, `large_block_allocator`, `loading_responsive` |
| Import slot swap | One pointer in the import table | `loading_readahead`, `gc_worker` |
| Call-site redirect | The target of one `call` | `texture_lowres`, `model_staging`, `pack_cache`, `image_resize` |
| Function replacement | A jump at the function's entry, often with a trampoline to the original | `light_cache`, `material_cache`, `ents_getall`, `trace_results`, `disp_shadows`, `physics_isqrt`, `threaded_bones`, `pose_buffers`, `ik_lock_check`, `fast_profiler`, `vgui_glyph_lookup`, `model_refresh`, `prop_lighting_threads` |
| Export redirect | Jumps at export entries, or an export table entry | `lua_vm`, `shaderapi_d3d12` |
| Instruction rewrite | A few bytes inside a function | `render_thread`, `threaded_bones` |

`render_thread` shows how small a patch can be. Source can run its draw calls on a separate thread, but `CMaterialSystem::EndFrame` in Garry's Mod forces that mode off behind a switch of its own (`gmod_mcore_test`). The patch removes that one decision:

```asm
; materialsystem+1ADF3, stock: use mode 0 unless the Garry's Mod switch is set
xor    edi, edi
test   eax, eax
cmovne edi, esi

; patched: always use the queued mode the engine chose
mov    edi, esi
```

The engine's own fallbacks run after this point and stay in place: device not ready, threading unavailable, deferred work pending. The code is in [qms.h](native/qms.h).

Three layers protect against a game update:

1. The launcher hashes the game binaries. An unknown combination sets `GTHRUSTER64_SAFE_MODE=1`.
2. `OptionOn()` answers "off" for every feature in safe mode, when the options file is missing, and for any key the file doesn't name.
3. Each patch compares the original bytes or pointers before it writes, and logs the reason if it declines.

Byte checks alone aren't enough. A structure can change its layout while the patched function stays identical, and that case is what the launcher's hash check is for.

## Lua: replacing the VM

**In short:** Garry's Mod ships an older LuaJIT that can't compile loops over `pairs()`. gthruster64 sends the game's Lua API to a current LuaJIT 2.1 that can.

### The problem

LuaJIT interprets code at first, then records hot paths (*traces*) and compiles them to machine code. The recorder in the shipped `2.1.0-beta3` aborts with "NYI bytecode" when it meets `pairs()` or `next`. Nearly every addon uses them, so a lot of hot code never leaves the interpreter.

### The swap

An audit of `lua_shared.dll` showed that Garry's Mod's own Lua layer (`CLuaShared`, `CLuaInterface`) reaches the VM only through exported `lua_*` and `luaL_*` functions. That makes the exports a clean seam:

```mermaid
flowchart TB
    A[Game bindings and gmcl_ / gmsv_ modules] --> B[CLuaInterface, unchanged]
    A --> C[lua_* exports]
    B --> C
    C -. stock .-> D[LuaJIT 2.1.0-beta3]
    C ==>|14-byte jump per export| E[LuaJIT 2.1, linked into the module]
```

[luavm.h](native/luavm.h) checks the `CLuaShared` vtable and the first 16 bytes of every export before it writes anything, because a partial swap would mix two VMs. It also refuses when a Lua state already exists.

The vendored [LuaJIT](third_party/luajit/) carries the changes Facepunch made to its copy. They compile under `LUAJIT_GMOD` and are marked `gthruster64:` in the source:

- `lua_State` is padded so that Garry's Mod's `ILuaBase*` sits at `+0x78`, where the game's bindings read it directly;
- the lexer accepts `//` and `/* */` comments;
- `table.insert` returns the position, `newproxy` creates typed userdata, and numbers format the same way;
- finalizers run with the right `ILuaBase*`, since LuaJIT 2.1 runs them on a separate Lua thread.

LuaJIT 2.1 also seeds its string hash randomly, which would change the order `pairs()` visits string keys in every start. `lua_pairs_order` places string keys by the unseeded hash of the game's own VM instead. Offline, the order matched stock in 100 of 100 random programs. The exception is a table with more than 8 keys of the same hash, which is rare enough that I've stopped worrying about it.

### Compiling more code

`jit_coverage` extends the trace recorder for patterns that are common in Garry's Mod: passing `...` through `hook.Call`, C metamethods such as `Vector.__index`, and using a C function's results as a variable-length argument list. Across 12 synthetic workloads this cut CPU cycles by a further 4.2%, and by 17% for `hook.Run` with varargs. What's left is mostly the C functions themselves.

### Keeping the garbage collector out of the way

LuaJIT's collector is incremental, except for one *atomic* phase that can't be split. Garry's Mod makes that phase expensive: it creates huge numbers of `Vector` and `Angle` userdata, and the atomic phase walks every userdata to look for finalizers.

| Switch | Idea | Result |
|---|---|---|
| `gc_udata_move` | Userdata that can't need a finalizer go on a separate list, so the walk skips them | Offline: the walk went from 13 to 15 ms down to 0.001 ms |
| `gc_pacing` | Steps of at most 0.25 ms with a budget per frame; large tables are marked in parts | Offline: the worst frame with a large heap went from 13.98 to 0.33 ms |
| `gc_worker` | A worker thread marks and sweeps while the game thread sleeps in the frame limiter | Offline: the worker did about 90% of the collector's work |

In game, the collector's worst time in a single frame was 0.39 ms over a 30-second window, where an earlier build had hit 59.6 ms. The pacing has an escape hatch: when the collector falls too far behind its plan, the frame budget stops applying, so memory use stays bounded.

Further reading: the comments in [lj_gmod.h](third_party/luajit/src/lj_gmod.h).

## Threading

**In short:** independent work moves to other cores, under one strict rule: **only one thread is ever inside a Lua state**.

That rule came from a bug. An early version called `lua_sethook` from its own thread. It raced with the game and left LuaJIT's hook flags stuck, which disabled hooks and new traces until the game restarted. Not a fun one to find.

| Thread | Owner | Work |
|---|---|---|
| Game thread | Engine | Simulation, Lua, building the frame |
| Render thread | Engine, enabled by `render_thread`; ours with our material system | Executing the queued draw calls |
| Draw workers | Ours, with our material system | Recording runs of draws into their own command lists, see [Parallel draw recording](#parallel-draw-recording) |
| Job workers | Engine, extended by `worker_pool` | Bone setup, particles and other engine jobs; static prop lighting rays during a load with `prop_lighting_threads` |
| Control thread | Module | Wakes every 100 ms; installs, schedules and logs |
| Loading threads | Module | Reading files ahead and unpacking map files |
| Collector worker | Module, off by default | Lua garbage collection during frame limiter sleeps |
| Shader workers | Module, with Direct3D 12 | Compiling shaders and creating pipelines |

**Job pool.** `CThreadPool::Start` caps itself at 3 workers. The module calls `Start` again on the idle pool, which adds threads without stopping it, up to one per physical core minus two. The two are left for the game and render threads. See [jobpool.h](native/jobpool.h).

**Threaded bones.** The engine already has a parallel bone pass, switched off by default. The difficulty is `Entity:AddCallback("BuildBonePositions")`, which runs Lua from inside bone setup. The engine checks for callbacks when it lists an entity, but not again when a worker picks it up. The module closes that gap on the worker:

```cpp
// bones.h: anything that could reach Lua goes back to the game thread
inline void HookWorker(void** item)
{
    char* ent = static_cast<char*>(*item);
    if (NeedsGameThread(ent)) { g_leftToGame++; return; }
    g_threaded++;
    g_origWorker(item);
}
```

**Collector worker.** This is the one case where another thread touches Lua data, so ownership is handed over explicitly. The game thread offers the state right before the frame limiter's `Sleep` and takes it back before doing anything else. An atomic state machine (`Game`, `Offered`, `Worker`) decides who owns it. The atomic phase and all finalizers stay on the game thread. See [gcworker.h](native/gcworker.h).

## Memory

**In short:** Source's allocator is fine for small blocks and slow for large ones, especially with several threads. gthruster64 takes over the large ones.

`tier0.dll` sends every block above 2048 bytes to the Windows heap. [bigalloc.h](native/bigalloc.h) handles blocks from 2049 bytes up to 4 MiB by swapping entries in the `g_pMemAlloc` vtable:

- it reserves one address range, divided into 44 size classes of 4 GiB each (address space, not memory);
- a block's size class follows from its address, so blocks need no header, and "is this block ours?" is a single range check;
- each class has its own short lock and reuses the most recently freed slot first;
- for slots of 64 KiB and up, at most 64 MiB of unused memory is kept before it goes back to Windows.

| Offline, ns per allocate and free, 4 to 256 KB | 1 thread | 4 threads | 8 threads |
|---|---|---|---|
| Stock | 1,224 | 12,007 | 39,451 |
| gthruster64 | 65 | 338 | 736 |

Real code also fills the blocks it allocates, so the gain in a real load is smaller than those ratios. Every block keeps 16 readable bytes after its end, because Source's `bf_read` reads whole words past the end of a buffer. Without that padding, `net.ReadFloat` could crash.

The allocator stays installed for the rest of the session, since the game holds blocks that only it can free.

## Textures, models and loading

**In short:** do less work up front, don't repeat work, and never leave the window unattended.

**Low-resolution-first textures** ([texstream.h](native/texstream.h)). On the test map the engine read about 4 GB for some 6,000 textures before the first frame. Textures have a built-in size limit field, so the module sets it to 512 pixels on first load. `CTexture::Bind` marks the textures that get drawn, and those are reloaded at full size for at most 3 ms per frame. With an earlier 128-pixel limit, the load frame fell from 7.1 to 8.6 s down to 3.8 s. The current limit is less visible and saves less; I haven't measured it again.

**Staged model builds** ([meshstage.h](native/meshstage.h)). The engine fills vertex buffers with small scattered writes, straight into *write-combined* graphics memory. That memory is fast for large sequential writes and slow for exactly this pattern. The module points the engine at ordinary memory, then copies the finished buffer in one pass. In one window, copying about 2.5 million vertices took 4.4 ms.

**File lookup cache** ([lookupcache.h](native/lookupcache.h)). Source tries each search folder in turn, and every miss costs a failed system call. The cache keeps folder listings for 10 seconds and answers one question only: "is this file certainly not here?" Anything else runs the original code. In one map load it answered 219,282 of 239,624 checks without a system call.

**Read-ahead** ([readahead.h](native/readahead.h)). The module records which 256 KB blocks a map load reads. On the next load of that map, two threads read the same blocks first, so Windows already has them cached. The game's own reads don't change, and an outdated list costs only some wasted reading.

**Pack cache** ([packcache.h](native/packcache.h)). Files inside a map can be LZMA-compressed, and the engine unpacks such a file completely on every read of it. The module unpacks them ahead of time on other threads and keeps the results while the map loads. Entries are found by a hash of their compressed bytes rather than by name, so a changed map can't return stale data. Offline, reading the 2,093 files of one server map twice went from 9.1 s to 0.6 s.

**Static prop lighting** (`prop_lighting_threads`). About half of the engine's "PrecacheLighting" step is tracing ambient sample rays for each static prop. Those rays are now traced on pool threads while the map loads, and the engine's own code uses the results, so the lighting is identical. In one in-game check on `rp_paralake_city_v6` the step took 4.7 s, down from 8.0 s, though other changes went into that same build.

**Addon mounts** (`model_refresh`). When `game.MountGMA` reloads a model, the engine walked every entity for each model in the addon and dropped the cached data of every animating one. Now only the entities that use a reloaded model lose theirs.

**Responsive loading** ([loadscreen.h](native/loadscreen.h)). Between loading steps, at most every 200 ms, the module repaints the loading screen and peeks at the window's message queue. It removes no messages, so input waits for the next normal frame.

## CPU rewrites of hot functions

**In short:** some engine functions are rewritten to give the same results with less overhead.

| Function | Why it is slow | The rewrite |
|---|---|---|
| Static lighting ([lightcache.h](native/lightcache.h)) | Each new cache entry visits every light on the map, and Garry's Mod uses a fine grid that creates many entries | An index by visibility cluster selects the lights worth visiting |
| Light styles ([lightstyles.h](native/lightstyles.h)) | Visits every light to find the few that have a style | A list of styled lights, built once per map |
| Terrain shadows ([dispshadow.h](native/dispshadow.h)) | Reads and writes 12 pointers through memory for every vertex | Keeps them in registers: 238 to 138 ns per decal offline |
| Inverse square root ([physsqrt.h](native/physsqrt.h)) | A store-to-load stall, then 4 dependent Newton steps | `sqrtsd` and `divsd` |
| Material lookup ([matcache.h](native/matcache.h)) | Normalises and interns the name on every call | Remembers which symbol a name maps to, then searches the live dictionary |
| `ents.GetAll` ([entsgetall.h](native/entsgetall.h)) | A chain of virtual calls for each entity | Pushes the entity's registry reference directly |
| Dynamic lights on the world ([lightmarks.h](native/engine/lightmarks.h)) | The engine walks its BSP tree for each light and frame, with cache misses at every node and surface | The same walk over a compact copy of the map: 34 to 40% less time offline with cold caches |
| Values recorded for interpolation ([varhistory.h](native/engine/varhistory.h)) | Each entity, variable, history and value is waited for in memory, one after the other | Fetches the next entities' memory ahead: 38% less time offline at 80 frames per second, more at higher rates |
| Nearest player ([nearestplayer.h](native/engine/nearestplayer.h)) | Up to eight virtual calls for each server slot, for each player | Reads the fields directly: 31 to 10 us for 26 players on 128 slots offline |
| Trace results ([traceresult.h](native/traceresult.h)) | Fetches the result table again for each of about 23 fields | Pushes the table once |
| Text drawing (`vgui_glyph_lookup`) | Character widths and glyphs found by tree searches per character | Cached answers inline: 1.4 to 3 times faster per character offline |
| Text after `surface.CreateFont` ([fontcache.h](native/fontcache.h)) | Windows draws every character on the screen again | Kept pixels answer for characters drawn before: 99 to 6 ms for 1273 characters offline, uploads not counted |

The results have to be the same, not merely close. The inverse square root is compared with the shipped function for every positive 32-bit float. The lighting code makes the same engine calls in the same order. Where a rewrite meets a case it doesn't cover, it calls the original function.

## Our own engine DLLs

**In short:** five engine DLLs have my own versions, written from what Garry's Mod's binaries actually do. The game loads them instead of its own when their switches are on. Everything is off by default.

### How the game finds them

The game loads its engine DLLs by name. [redirect.h](native/redirect.h) patches `LoadLibraryExW` in `kernelbase.dll` before the game loads any of them, and turns a request for one of the five names into our file in `GarrysMod\gthruster64\bin\win64`, if all of this holds:

- its `mod_*` switch is on;
- our file exists, and so do the DLLs it needs beside it (`g64render.dll`, `g64stream.dll`);
- the DLL it depends on is redirected too (our data cache reads through our file system);
- the DLL's build lock lists the game's current `engine.dll`, `client.dll` and the DLL it replaces.

Otherwise the game gets its own file and the log says which condition failed. The build lock is an export, `G64TestedBuilds`, a list of SHA-256 hashes made at build time from the game the DLL was tested on ([tested_builds.h](native/tested_builds.h)). A copy is kept in [tested-builds/](native/tested-builds/), so a machine without the game, like the GitHub build, makes the same DLLs.

### Where the layouts come from

A DLL that the game's closed binaries call has to present exactly the interfaces they expect: the same vtable slots, the same structure offsets. I take those from the game's own DLLs by disassembly, not from the public SDK, which differs in plenty of places. For the shader API the slot-by-slot evidence is in [gmod-vtables.md](native/sa12/gmod-vtables.md); for the other DLLs it's in the code comments, next to each function. Between my own DLLs the interfaces are mine and are designed around Direct3D 12.

When my DLL behaves differently from the stock one, the fix comes from reading what the stock DLL does at that point, and the comment in the code names the address. Some recent examples:

| Symptom | What the stock DLL does | Where it is now |
|---|---|---|
| Every start at 640x480, and that size saved again | `GetDisplayMode` returns the desktop's mode (materialsystem 0x1CF10). The engine limits the saved window size to it at start (engine 0x1131D3) | [material_system.cpp](native/matsys/material_system.cpp) |
| "Too many vertex format changes", the world missing for a frame | A material's vertex format covers its flashlight passes too (0x48370), and those passes are recorded with the flashlight flag set (0x49790). Seen in game since: 11 world meshes in stock's five formats | [shader_system.cpp](native/matsys/shader_system.cpp) |
| Decals and blood failing with `uses unknown shader "Subrect"` | Sub-rectangle materials are their own class, `CMaterialSubRect` (vtable 0xAF1A0), and the shader DLLs of every DirectX level load in a fixed order | [native/matsys/](native/matsys/) |
| Fonts inside workshop addons not loading | The client loads fonts only from paths also listed under "workshop" (client 689F0), and stock copies addons to `cache/workshop` (0x51630) | [native/fs/](native/fs/) |
| A crash when the game quits | The studio renderer is unloaded after the material system shut down, so its last calls must not need the render queue, and console variables leave at `Disconnect` | [studio_services.cpp](native/matsys/studio_services.cpp) |

### What each one does differently

| DLL | Main changes |
|---|---|
| `materialsystem.dll` | Materials and textures load on worker threads. The game thread records each frame into a queue, our render thread plays it on Direct3D 12, with runs of draws split across worker threads. Name lookups use a hash table |
| `shaderapidx9.dll` | Direct3D 12 instead of Direct3D 9, see the next section |
| `studiorender.dll` | Models drawn from our own buffers; skinning and face flex on the graphics card; far static props at lower LODs |
| `datacache.dll` | Model, collision and animation data read through our file system in the background |
| `filesystem_stdio.dll` | Reads on background threads; archives and map files indexed once per mount, addons indexed per pack |

There is one Direct3D 12 renderer: the material system, the shader API and the model renderer are fronts that hand their calls to `g64render.dll`. Physics (`vphysics.dll`) isn't replaced. A Jolt-based design exists, but it's parked until the rendering side is done.

## Rendering and Direct3D 12

**In short:** a renderer replaces the engine's Direct3D 9 backend at its own interface boundary, with no Direct3D 9 underneath. It's off by default and unfinished.

### Where it plugs in

The material system, the model renderer and the shader DLLs never call Direct3D themselves. They go through the *shader API*, a set of interfaces implemented by `shaderapidx9.dll`. The module redirects that DLL's `CreateInterface` export and supplies its own implementation:

```mermaid
flowchart TB
    MS[materialsystem, studiorender, shader DLLs] --> SI[IShaderAPI, IShaderDevice, IShaderShadow, IMesh]
    SI -->|default| D9[shaderapidx9.dll] --> R9[Direct3D 9]
    SI -->|shaderapi_d3d12=1| SA[sa12/shaderapi12.cpp] --> R12[Direct3D 12]
    SA -.->|no usable device| D9
```

The interface headers had to match Garry's Mod's binaries, which differ from the public SDK. `IShaderAPI` has 258 slots instead of 259, for example, and four of them exist only in Garry's Mod. The corrected headers are in [sa12/gmod/](native/sa12/gmod/), and the evidence for each slot is in [gmod-vtables.md](native/sa12/gmod-vtables.md).

### From a Source material to a D3D12 draw

| Source concept | Direct3D 12 counterpart | File |
|---|---|---|
| Shadow state (a material's fixed state) | Pipeline state object, cached by hash | [shadow.h](native/sa12/shadow.h), [draw.h](native/sa12/draw.h) |
| Dynamic state (constants, matrices, fog, lights) | Constant buffers, reused while unchanged | [dynamic.h](native/sa12/dynamic.h) |
| Static meshes | Default-heap buffers, written through an upload copy | [mesh.h](native/sa12/mesh.h) |
| Dynamic meshes | Mapped upload memory, one chain per frame slot | [mesh.h](native/sa12/mesh.h) |
| Textures and render targets | Resources with views in shader-visible heaps | [texture.h](native/sa12/texture.h) |
| `.vcs` shader files | Shader Model 5 bytecode, cached on disk | [shaders.h](native/sa12/shaders.h) |
| Present | Flip-model swap chain, three frame slots paced by a fence | [frame.h](native/sa12/frame.h) |

Textures and samplers use one descriptor table per register, pointing at descriptors that already exist, so a draw copies no descriptors. In the offline benchmark, 10,000 draws take 4.4 ms on the calling thread, down from 80.9 ms before the draw path was rewritten this way.

### Per-draw cost on the render thread

Once the game thread stopped being the limit, the render thread was. Profiling the city view on `rp_paralake_city_v6` put it at about 3 µs per draw, spread thinly: the stock `stdshader_dx9.dll` code (each material's `DrawElements`) at 15% self and about 66% including our callbacks, our shader API at about 35%, the driver at 10%. No single fix there is worth more than a few percent, so the work of 20 December was a pile of small ones: upload blocks sized to what is in flight, bind records reused, only the drawn range of a mesh sent, repeat draws reusing their upload, cheaper texture binds and state transitions. Together with the game-thread work, the view over the city from 5,000 units up went from 45.8 to 21.9 ms a frame, with the picture unchanged. The street view barely moved (6.48 to 6.18 ms).

### Parallel draw recording

Trimming each draw only goes so far when one thread still does every draw in sequence. Source assumes that, and its shader DLLs keep their draw state in globals, which is the real obstacle.

The new executor in [parallel_draws.h](native/matsys/parallel_draws.h) cuts each run of plain draws (between target changes, clears, copies, queries and other serial commands) into up to four slices. Each worker records its slice into its own D3D12 command list, with its own copy of the stock shader DLL (written to disk and loaded separately, so its globals are its own), its own shader API state and its own render context. The render thread replays state between slices and submits all the lists in order. If a worker would have to touch anything other threads read, such as a texture binding, a material load, a pipeline or a target, that run falls back to the render thread. With fewer than two workers available, or if the DLL copies can't be made, everything runs on one thread as before.

The draw test checks that the workers produce the same pixels as one thread. **It has not been measured in game yet.** My estimate from the profile is a saving of 3 to 4 ms on the 7.6 ms city view, but that's an estimate, and I'd rather replace it with a number than repeat it.

### Shaders

Garry's Mod ships compiled Shader Model 1, 2 and 3 bytecode, which Direct3D 12 doesn't accept. [sm3hlsl.h](native/sm3hlsl.h) translates it to HLSL, and the system's `d3dcompiler_47` compiles that to Shader Model 5. All 349,969 distinct SM2 and SM3 shaders found in the game's files compile, and SM1 is translated too. In a separate test, 2,000 pixel shaders were drawn by Direct3D 9 from the original bytecode and by Direct3D 11 from the translation. With the constant range materials normally use, all 2,000 gave the same pixels.

Much of the translation is making Direct3D 9's implicit rules explicit: the half-pixel offset, alpha test, fog, and `0 * infinity` being 0.

Compiling on first use would stutter, so [warmup.h](native/sa12/warmup.h) records which pipelines each map used. On the next visit it creates them on worker threads during the load and waits for them for at most 4 seconds. An `ID3D12PipelineLibrary` keeps them between sessions.

### Image quality

All of these need the Direct3D 12 renderer and run before the interface is drawn, so the HUD stays sharp.

| Feature | What it does |
|---|---|
| Anti-aliasing | MSAA 2x/4x/8x, SMAA, TAA, CAS sharpening, DLAA through `g64dlaa.dll`, or FSR through `g64fsr.dll`. DLAA runs NVIDIA's DLSS at native size with camera motion vectors from depth. FSR takes the same inputs, and AMD's runtime picks the FSR version for the card. Either one's instance is created on its own thread with its own command list; TAA runs until it's ready, so the switch frame costs 3 to 5 ms instead of about 56 |
| Ambient occlusion | GTAO from the depth buffer |
| Flashlight shadows | 2048-pixel shadow maps, optionally with a rotated 16-tap filter for soft edges |
| Filmic HDR | An ACES-fitted curve on HDR maps instead of Source's scale-and-clip |
| Reversed depth | 32-bit float depth with near at 1 and far at 0, so distant and coplanar surfaces stop fighting |
| Mip bias | -0.5 for anisotropically filtered textures, -0.25 otherwise. Anisotropy itself comes from the game's Filtering Mode |
| HDR output | An HDR10 swap chain on monitors Windows has HDR on for. Highlights are expanded to the display's peak; the interface follows Windows' SDR white level for that monitor ([hdr_output.h](native/sa12/hdr_output.h)) |
| Render distance | The far plane follows the chosen distance; distance fades are off above the default; far static props take lower LODs, sub-pixel ones are skipped, and their decals and shadows are culled below about 4 pixels on screen |

### Changing video settings while playing

**In short:** with the Direct3D 12 renderer and the replacement material system on, a new resolution or window mode takes effect within a frame or two. Nothing is unloaded.

In the stock game, applying a new resolution resets the Direct3D 9 device. A reset is only allowed after every render target, dynamic buffer and other device-owned resource has been released, and all of them are created again afterwards. The engine reloads materials and lightmaps around it. On a large map that's the freeze you see after pressing Apply, and a reset that fails ends the game.

Direct3D 12 has no device reset. The device, textures, meshes, compiled shaders and pipeline states don't depend on the window's size, so they stay. A mode change does this instead:

1. The engine hands the new configuration to the material system ([system_config.cpp](native/matsys/system_config.cpp), `OverrideConfig`). It's compared with the old one field by field, using the same test as the stock DLL, to decide what the change touches.
2. If the size, refresh rate or window mode changed, the change is noted and applied at the end of the current frame, so no frame is drawn half in the old size ([material_system.cpp](native/matsys/material_system.cpp), `applyVideoMode`).
3. The render thread finishes the frames it still has. The engine's mode-change callbacks run, so the HUD and menus lay themselves out again.
4. The swap chain's buffers are resized ([frame.h](native/sa12/frame.h)).
5. Render targets whose size depends on the screen, such as the frame copy used for refraction and the depth buffer, are created again at the new size, by the stock size rules. Fixed-size targets aren't touched.

Only step 5 creates anything, and it creates a handful of empty textures.

| Setting you change | What is redone |
|---|---|
| Resolution, windowed or full screen, borderless | Swap chain buffers and screen-sized render targets |
| Vertical sync | Nothing. The next frame is presented with the new setting |
| Texture detail, filtering mode | Textures are read again at the new detail in the background and swapped in together |
| Shader detail, specular, bump mapping, HDR level | Materials pick their shader variants again (about 0.1 s on a big map) |
| Anything else on the video page | Nothing in the renderer |

Measured on the development PC on `rp_paralake_city_v6`, going from 1920x1440 to 2560x1440 while standing in the map: two slow frames of 147 ms and 74 ms, then normal frame times. I haven't timed the stock game doing the same change.

The size you pick is saved by the game as before, in its own registry settings.

### Status

With every module on, the renderer draws `rp_paralake_city_v6` correctly on the development PC: models, the HUD, menus, colour correction, the flashlight with its shadows, and resolution changes while playing. A map load from the menu took 24 to 39 s in recent checks with the window answering throughout. It still has open bugs, see [Known problems](#known-problems).

An earlier approach implemented the Direct3D 9 API on top of Direct3D 12 ([d3d9on12.h](native/d3d9on12.h)). It's retired, but its shader translator lives on.

## Profiling and diagnostics

**In short:** the module measures the game from the inside and publishes the numbers through shared memory, so the everyday tools need no administrator rights. All of it works with the Direct3D 12 renderer and our material system too.

| Source | What it gives you |
|---|---|
| Telemetry ([telemetry.h](native/telemetry.h)) | A lock-free, single-writer ring of frames and events, read by the overlay and benchmarks. Under Direct3D 12 it includes the render queue's wait and busy time and GPU busy time from timestamp pairs |
| Sampling profiler ([profiler.h](native/profiler.h)) | Stacks of the game and render threads at about 1 kHz while an F10 benchmark runs |
| Hitch report | Frames of at least 10 ms and 2.5 times the usual length, with the engine stages that caused them |
| VProf summary | Source's own profiler scopes, logged every 30 seconds. With `fast_profiler`, [vprofrec.h](native/vprofrec.h) records them instead of `tier0` |
| Load profile ([loadprof.h](native/loadprof.h)) | What ran during the five longest steps of a load |
| Slow-frame report ([core/](native/core/)) | Every frame of 50 ms or more, with the time of each recorded scope per thread. Frames the engine slows on purpose while its window is in the background are left out |
| Stack samples of slow frames | For the first slow frames, the game thread's stacks sampled from outside, with the most frequent places |
| ETW capture | System-wide trace with context switches; needs administrator rights |

The sampler suspends a thread, copies its registers and part of its stack, and resumes it before unwinding. Nothing that could take a lock runs while the thread is suspended, because that thread might hold the same lock. Faults inside the sampler's guarded stack reads are expected and are kept out of the fault log.

### Command-line tool

| Command | Purpose |
|---|---|
| `gthruster64 stress` | Scripted benchmark, normal game against gthruster64. Temporarily installs its own test addon |
| `gthruster64 bench [seconds]` | Records the running game |
| `gthruster64 compare A.bench.json B.bench.json` | Compares two benchmarks |
| `gthruster64 capture` | Records with ETW and writes a report |
| `gthruster64 launch [arguments]` | Starts the game with the module, without the launcher |
| `gthruster64 re <module>!sub_<rva>` | Shows a function's strings, calls and callers |

Run it without arguments for the main options.

## Building

This section is for developers. Players only need the [installation](#installation) steps.

### Prerequisites

- Visual Studio with the C++ desktop workload. The scripts look for Visual Studio 18 Community first, otherwise the newest installed Visual Studio with the C++ tools (found with `vswhere`).
- A Windows SDK with the Direct3D 12 headers.
- The .NET 10 SDK, and internet access for the first build: it downloads the NuGet packages, and `package.cmd` also downloads the .NET runtime files for `win-x64`.
- The [Source SDK 2013 Community Edition](https://github.com/Nbc66/source-sdk-2013-ce) in `sdk2013\` at the repository root. See [Source SDK](#source-sdk).
- Optional: NVIDIA's [DLSS SDK](https://github.com/NVIDIA/DLSS) in `third_party\nvidia-dlss\`, for DLAA. It isn't part of this repository and is never committed. With it, `build.cmd` builds `g64dlaa.dll` and `package.cmd` ships it with NVIDIA's `nvngx_dlss.dll` and license in `gthruster64\bin\win64`. Without it, as in the GitHub build, there is no DLAA.
- Optional: AMD's [FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), the contents of its `Kits\FidelityFX` folder in `third_party\amd-fsr\`, for FSR. It's never committed either. `package.cmd` ships AMD's two DLLs and license beside `g64fsr.dll`.
- Garry's Mod, installed through Steam, for the tests and for updating the build lock. A build without it uses the build lock kept in [tested-builds/](native/tested-builds/).
- Python 3, only for regenerating generated files and extracting the shader corpus.

### Source SDK

`sdk2013\` isn't part of this repository and is never committed. Clone the [Source SDK 2013 Community Edition](https://github.com/Nbc66/source-sdk-2013-ce) there, at commit `de3c38e`:

```powershell
git clone https://github.com/Nbc66/source-sdk-2013-ce.git sdk2013
```

```powershell
git -C sdk2013 checkout de3c38e
```

It's Valve's Source SDK 2013 with the fixes current Visual Studio versions need; Valve's own repository doesn't compile with them. The build reads `sdk2013\mp\src`:

| Path in `sdk2013\mp\src` | Used for |
|---|---|
| `public\`, `common\` | Interface headers |
| `tier1\` | `KeyValues` and the string helpers it needs, compiled into our DLLs |
| `utils\lzma\C\` | The LZMA decoder |

Where Garry's Mod's interfaces differ from the SDK's, the corrected headers in [sa12/gmod/](native/sa12/gmod/) and [matsys/gmod/](native/matsys/gmod/) are used instead. The GitHub build fetches the SDK the same way, see [Releases on GitHub](#releases-on-github).

The C# tool, LuaJIT and `vmdiff` build without `sdk2013\`.

### Steps

Run these from the repository root, in this order. Output folders are created as needed.

1. Build the C# tool:

   ```powershell
   dotnet build gthruster64.csproj -c Release
   ```

2. Build LuaJIT. `build.cmd`, `build-vmdiff.cmd` and `build-jitcov.cmd` call this themselves; it only rebuilds when the files of `third_party\luajit` differ from its last build:

   ```powershell
   .\native\build-luajit.cmd
   ```

3. Build everything: the module, the launcher, the core, the renderer and the five engine DLLs. Unchanged outputs are skipped, so a second run takes seconds:

   ```powershell
   .\native\build.cmd
   ```

4. Create a package in `release\`. This raises the last number in [release-version.txt](release-version.txt) by one, so every package has its own version:

   ```powershell
   .\native\package.cmd
   ```

   With `release`, the version stays as it is and the package has no `.pdb` files. This is what the GitHub releases contain:

   ```powershell
   .\native\package.cmd release
   ```

`package.cmd` records the game installed on your PC as the tested build, which is what turns the features on for that version, and keeps a copy in [tested-builds/](native/tested-builds/). Commit that copy with the change, because the GitHub build uses it. Only package a build for other people after the tests and an in-game check have passed.

### Releases on GitHub

[.github/workflows/release.yml](.github/workflows/release.yml) runs for every push to `main` that changes anything besides the README, the license or `.gitignore`. It reads the version in [release-version.txt](release-version.txt) first, and stops if that version is already released. Otherwise:

1. It fetches the Source SDK 2013 Community Edition into `sdk2013\`, at the same commit as above.
2. It runs `build.cmd`, then `package.cmd release`.
3. It fails if the zip contains any `.pdb`, `.ilk`, `.exp`, `.lib`, `.map` or object file.
4. It publishes the zip as a release tagged `v<version>`.

Local builds and GitHub releases share one version number, for example `0.2.79`. Every local package raises it, and a push to `main` with a number that isn't released yet publishes it. Not every local package is pushed, so numbers can be missing on GitHub, and a lot of the work described here is newer than the latest release.

The build lock of a GitHub release is the one in [tested-builds/](native/tested-builds/), so it's only as current as the last package made next to the game.

There's no Visual Studio solution. [gthruster64.csproj](gthruster64.csproj) opens in Visual Studio on its own; the native code is built with the scripts above.

### Repository layout

```text
.github/workflows/         the release build
assets/logo/               logo and icons
*.cs, gthruster64.csproj   C# tool: overlay, benchmarks, reports, reverse engineering
report.html                the benchmark report page the C# tool fills in
stress/                    Lua scenario for the scripted benchmark
native/                    in-game module, one header per feature, and its tests
  gthruster64_dll.cpp      entry point, options, installation, logging
  redirect.h               the redirect loader for our engine DLLs
  gameui_video.h           the extra rows on the game's Advanced video page
  core/                    gthruster64_core.dll: jobs, log, frame profiler
  launcher/                launcher, installer, default options
  sa12/                    Direct3D 12 shader API
  dlaa/                    g64dlaa.dll, NVIDIA DLAA through the DLSS SDK
  fsr/                     g64fsr.dll, AMD FSR at native resolution through the FSR SDK
  matsys/                  material system, render queue, parallel draw recording
  render/                  texture library and renderer options
  sr/                      model renderer (studiorender)
  dc/                      data cache
  fs/                      file system
  stream/                  g64stream.dll, background reads and decoding
  engine/                  engine frame and map load takeovers
  tested-builds/           the build lock used where the game is not installed
third_party/luajit/        LuaJIT 2.1 with the Garry's Mod changes
release-version.txt        the version of local builds and GitHub releases
```

### Dependencies

| Dependency | Used for | How it is included |
|---|---|---|
| [LuaJIT 2.1](https://luajit.org/) | The replacement Lua VM | Vendored, pinned in [luajit.commit](third_party/luajit.commit), linked statically |
| LZMA SDK decoder | Reading `.vcs` shader files and compressed map files | Not included; compiled from `sdk2013\` |
| Source SDK 2013 `tier1` | `KeyValues` and string helpers in our engine DLLs | Not included; compiled from `sdk2013\` under the SDK license |
| NVIDIA DLSS SDK (NGX) | DLAA in `g64dlaa.dll` | Not included; `nvsdk_ngx_s.lib` linked statically, `nvngx_dlss.dll` shipped beside it under NVIDIA's license |
| AMD FSR SDK 2.4.0 | FSR in `g64fsr.dll` | Not included; AMD's loader and upscaler DLLs shipped beside it under AMD's license |
| Iced | x86 disassembly in the C# tool | NuGet |
| Microsoft TraceEvent | Reading ETW traces | NuGet |

## Testing

A mistake in a patch crashes the game, so patches are tested outside it first. The tests load the real game DLLs into a small process and compare the original code with the replacement.

Run these from the repository root, after the [build steps](#steps). `build-vmdiff.cmd` needs LuaJIT, and `build-tests.cmd` needs `sdk2013\`.

```powershell
.\native\build-tests.cmd
```

```powershell
.\native\build-vmdiff.cmd
```

The programs end up in `native\obj`:

| Program | Arguments | Checks |
|---|---|---|
| `selftest` | Folder with the module, see below | Every engine patch: same results, clean removal, refusal on unknown code |
| `vmdiff` | None | The new Lua VM against the stock one, including Garry's Mod's own interface code |
| `sa12test` | None | The Direct3D 12 renderer through the real interfaces |
| `vcstest` | None | Reading every `.vcs` shader file in the game's archives |
| `shadertest`, `shadereq` | Shader corpus folder, see below | Shader translation: that it compiles, and that the pixels match |
| `allocbench` | The game's `bin\win64` folder | Allocator correctness and speed |
| `launchertest` | None, but run it from `native` | Integrity check, launch options, updates and settings |
| `telemetrytest` | Path of `gthruster64-ingame.dll` | Shared memory layout |
| `profilertest` | None | The sampler |
| `d3dtest`, `d12test` | None | The retired Direct3D 9 layer |

The engine DLLs have their own tests, built and run by their scripts:

| Script | Programs | Checks |
|---|---|---|
| `build-matsystem.cmd test` | `matsystemtest`, `studiotest`, `layouttest` | The material system through the game's own interfaces: loading, frames, render targets, video modes and the time of each setting change, lightmaps; models; vtable layouts against the game's DLLs |
| `build-draw.cmd` | `drawtest` | Drawing through the queue, including parallel draw recording against one thread, pixel for pixel |
| `build-sr.cmd` | `srtest`, `modeltest`, `drawtest`, `vertextest`, `triangletest`, `eyeglinttest`, `asynctest`, `fronttest` | The model renderer: model data, drawing, vertex layouts, triangle queries, eye glints, background loading, the DLL front |
| `build-textures.cmd` | `texturetest` | The texture library: formats, sizes, render target rules |
| `build-fs.cmd`, `build-dc.cmd` | `fstest`, `dctest` | The file system and the data cache |

`build-jitcov.cmd` and `build-gcassert.cmd` build two more, for JIT coverage and for collector stress tests with LuaJIT's assertions on.

`selftest` needs a folder that holds the module and a generated list of call sites. The C# build output works once `build.cmd` has run:

```powershell
.\bin\Release\net10.0-windows\gthruster64.exe gcsites
```

```powershell
.\native\obj\selftest.exe bin\Release\net10.0-windows
```

Its pack cache test needs a map that a server has sent you (`garrysmod\cache\map_pack.bsp`) and is skipped without one.

`shadertest` and `shadereq` read shaders extracted from the game. The corpus is about 350,000 small files, so pick a folder outside the repository:

```powershell
py native\shadercorpus.py "C:\Program Files (x86)\Steam\steamapps\common\GarrysMod" C:\shader-corpus
```

```powershell
.\native\obj\shadertest.exe C:\shader-corpus
```

Several tests only work with the game in the default Steam folder, `C:\Program Files (x86)\Steam`.

## Contributing

Bug reports with logs and measurements from different hardware and servers help more than anything else. For code changes:

1. **Measure first.** Show where the time goes before you optimize it. A timer inside a function that runs per vertex mostly measures itself.
2. **Stay native.** Don't inject, wrap or replace Lua, and don't solve a problem by asking players to change console settings.
3. **Keep behaviour identical.** If a rewrite can't cover a case, call the original function.
4. **Check before patching.** Compare the original bytes or pointers, log why a patch was refused, and make removal possible where you can.
5. **Respect the Lua rule.** Only one thread may be inside a Lua state at a time.
6. **Add a switch and an offline test.** A new key goes in [gthruster-options.txt](native/launcher/gthruster-options.txt) and in `Features()` or `DependentSwitches()` in [launcher_core.h](native/launcher/launcher_core.h).
7. **Think beyond one server.** Addon mixes differ a lot, so test on more than one.

A patch usually lives in its own header, which opens with a comment explaining the engine's behaviour, the change and why it's safe. Those comments are the most detailed documentation in the project, more so than this file.

Changes that hide gthruster64 from anti-cheat software will not be accepted.

## License

gthruster64 is released under the [BSD 3-Clause License](LICENSE). Third-party code keeps its own terms: LuaJIT is under the MIT license ([COPYRIGHT](third_party/luajit/COPYRIGHT)), and the interface headers in [sa12/gmod/](native/sa12/gmod/) are adapted from Valve's and remain under Valve's copyright.

Garry's Mod is made by Facepunch Studios, and Source is made by Valve. This project isn't affiliated with either.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo/icon-dark.svg">
    <img src="assets/logo/icon.svg" alt="gThruster64 icon" width="48">
  </picture>
</p>
