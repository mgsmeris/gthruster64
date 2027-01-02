<p align="center">
  <img src="assets/readme/banner.jpg" alt="gThruster64: more frames and fewer stutters for 64-bit Garry's Mod" width="100%">
</p>

<p align="center">
  <a href="https://github.com/mgsmeris/gthruster64/releases/latest"><img src="https://img.shields.io/github/v/release/mgsmeris/gthruster64?style=for-the-badge&label=download&color=e8780c" alt="Download the latest release"></a>
  <a href="https://discord.gg/yP444R6JHj"><img src="https://img.shields.io/badge/Discord-join-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join the Discord server"></a>
  <img src="https://img.shields.io/badge/Windows-64--bit-2f8cff?style=for-the-badge" alt="Windows 64-bit">
  <img src="https://img.shields.io/badge/C%2B%2B-20-2f8cff?style=for-the-badge" alt="C++20">
  <img src="https://img.shields.io/badge/Direct3D-12-2f8cff?style=for-the-badge" alt="Direct3D 12">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-BSD--3-5a6470?style=for-the-badge" alt="BSD 3-Clause license"></a>
</p>

<p align="center">
  <a href="#results">Results</a> ·
  <a href="#features">Features</a> ·
  <a href="#screenshots">Screenshots</a> ·
  <a href="#install">Install</a> ·
  <a href="#settings">Settings</a> ·
  <a href="#find-out-what-is-slow">Profiler</a> ·
  <a href="#how-it-works">How it works</a> ·
  <a href="#build-it-yourself">Build</a> ·
  <a href="#questions">Questions</a> ·
  <a href="https://discord.gg/yP444R6JHj">Discord</a>
</p>

Garry's Mod does most of its work on one CPU thread, so a faster graphics card often changes nothing on a busy server. gThruster64 rewrites the slow parts of the engine in native C++ and spreads work over the cores that sit idle. It swaps in a newer Lua VM, brings its own versions of five engine DLLs, and can draw the game with Direct3D 12.

It installs beside the game, starts from the normal Play button in Steam and changes none of the game's own files.

> [!IMPORTANT]
> gThruster64 changes the game's code in memory while it runs. Neither Valve nor Facepunch has reviewed or approved it, and nobody can promise that an anti-cheat accepts it. Read [Anti-cheat and multiplayer](#anti-cheat-and-multiplayer) before you join a server with it.

## Results

The same busy roleplay server, map and PC, played twice on one evening: once with gThruster64 and nearly every setting on, once with everything off except the recorder.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/readme/chart-session-dark.svg">
  <img src="assets/readme/chart-session-light.svg" alt="Average framerate 77.5 fps against 55.0. 99 of 100 frames take at most 30.4 ms against 46.3. Frames slower than 33 ms per minute: 42 against 99." width="100%">
</picture>

And every frame of those 72 seconds, in milliseconds. Each spike is a slow frame, so lower and flatter is better.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/readme/chart-frametimes-dark.svg">
  <img src="assets/readme/chart-frametimes-light.svg" alt="Frame times in milliseconds over 72 seconds. The normal game has 7 frames over 100 ms, gThruster64 has 3." width="100%">
</picture>

<details>
<summary><b>How this was measured</b></summary>

| | gThruster64 | Normal game |
|---|---:|---:|
| Average framerate | 77.5 fps | 55.0 fps |
| Median frame | 12.0 ms | 16.4 ms |
| 95 of 100 frames within | 22.8 ms | 30.0 ms |
| 99 of 100 frames within | 30.4 ms | 46.3 ms |
| Frames slower than 33 ms, per minute | 42 | 99 |
| Players on the server, average | 28 | 25 |
| Models drawn per frame, average | 128 | 127 |

- Version 0.2.83 on 28 December 2026, with nearly every setting on, including DirectX 12 and all five engine DLLs. Those are off in a new installation, see [Settings](#settings).
- Ryzen 7 3700X, GeForce RTX 3060, 2560x1440.
- Both columns cover seconds 20 to 92 after joining. It is live play on one server, so the views were alike but not identical.
- This is one PC and one server. Your numbers will differ. [Measure your own game](#find-out-what-is-slow) and share what you find.

</details>

### Single functions

These are the biggest differences in the offline benchmarks, which run the original code and the rewrite side by side. They show how much one function gained. The framerate gains less, because a frame consists of thousands of such pieces.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="assets/readme/chart-functions-dark.svg">
  <img src="assets/readme/chart-functions-light.svg" alt="Share of the original time left: memory blocks 2 %, text after a new font 6 %, packed map files 7 %, surface.DrawPoly 24 %, nearest player 32 %, pairs loop 38 %, terrain shadow 58 %." width="100%">
</picture>

## Features

<table>
<tr>
<td width="50%" valign="top">

### Newer Lua VM

Addons run on LuaJIT 2.1, which compiles loops over `pairs()` that the game's own version can only interpret. Marking and sweeping memory run in steps of at most 0.25 ms. One step per collection cannot be cut; it took 2 to 5.5 ms in recorded sessions on a large server.

</td>
<td width="50%" valign="top">

### Direct3D 12 renderer

A renderer written for Source's material system, with a render thread, parallel command recording and a pipeline cache that is warmed up while the map loads.

</td>
</tr>
<tr>
<td valign="top">

### Work on all cores

Animation, model meshes, materials, textures and file reads move to worker threads. The engine itself stops at 3 workers.

</td>
<td valign="top">

### Shorter loads, no dead window

Maps and addons you have played before load from a prepared cache. The window keeps answering while you join a server, and the loading bar shows real progress.

</td>
</tr>
<tr>
<td valign="top">

### Modern picture options

SMAA, TAA, MSAA, FSR and DLAA, ambient occlusion, soft flashlight shadows, HDR output and a render distance slider, all in the game's own video options.

</td>
<td valign="top">

### Built-in profiler

An overlay with live frame times, one-key benchmarks, and a report after every session that names the addon, hook or engine stage behind the slow frames.

</td>
</tr>
</table>

### What it fixes

| You notice | Common cause | What gThruster64 does |
|---|---|---|
| Low framerate on servers with many addons | Lua that the game's LuaJIT cannot compile | Runs it on a version that can |
| A hitch every few seconds | Lua cleans up memory in one large step | Spreads the cleanup over many small steps |
| A stutter when props, cars or players appear | Models and textures prepared on the game thread | Prepares them on worker threads, small textures first |
| A freeze when an addon opens its menu | A new font makes Windows draw all text again | Keeps the characters already drawn |
| "Not responding" while joining | The game ignores its window during long steps | Keeps window and loading screen alive |
| A long freeze after changing the resolution | Direct3D 9 throws everything away and starts over | Direct3D 12 resizes only the picture buffers |

### Compared with the normal game

| | Normal game | gThruster64 |
|---|:---:|:---:|
| Graphics API | Direct3D 9 | Direct3D 12 (optional) |
| Lua | LuaJIT 2.1.0-beta3 | Current LuaJIT 2.1 |
| Engine worker threads | 3 | One per physical core, minus two |
| Anti-aliasing | MSAA | MSAA, SMAA, TAA, CAS, FSR\*, DLAA\* |
| HDR monitors | No | Yes |
| Render distance | Set by the map | Up to the whole map |
| Resolution change | Device reset | A frame or two |
| Session report | No | Yes |

<sub>\* FSR and DLAA run on files from AMD and NVIDIA. They are not in the download: the launcher [offers to fetch them](#files-from-amd-and-nvidia). DLAA needs an NVIDIA card with DLSS, and a build made with NVIDIA's SDK, which the GitHub releases are not.</sub>

## Screenshots

All four are drawn by the Direct3D 12 renderer with SMAA at 2560x1440, on `rp_paralake_city_v6`.

<table>
<tr>
<td width="50%"><img src="assets/readme/city.jpg" alt="View over the rooftops of a city with skyscrapers on the horizon"></td>
<td width="50%"><img src="assets/readme/street.jpg" alt="Shopping street with autumn trees and lit shop windows"></td>
</tr>
<tr>
<td><img src="assets/readme/townhall.jpg" alt="Town hall under a blue sky, seen from across the street"></td>
<td><img src="assets/readme/cafe.jpg" alt="Terrace of a café between red and orange trees"></td>
</tr>
</table>

## Install

> [!TIP]
> You need 64-bit Windows and Garry's Mod from Steam with the 64-bit game (`gmod_win64.exe`). DirectX 12 mode also needs a graphics card with a Direct3D 12 driver; it has only been tested on an NVIDIA RTX 3060.

1. Download `gthruster64-<version>.zip` from the [latest release](https://github.com/mgsmeris/gthruster64/releases/latest) and unpack it outside the Garry's Mod folder.
2. Close Steam completely with **Steam > Exit**.
3. Run `gthruster64-launcher.exe` and choose **Yes** when it asks to set the launch option.
4. Start Steam and press **Play**.

A small window appears for 3 seconds. Do nothing and the game starts with gThruster64.

<p align="center"><img src="assets/readme/launcher.png" alt="The launcher window with the buttons Start now, Settings and Start without gThruster64" width="560"></p>

<details>
<summary><b>Setting the launch option by hand</b></summary>

If Steam was still running, the installer puts the launch option on your clipboard. Paste it in Steam under **Garry's Mod > Properties > Launch Options**. With your own path it looks like this:

```text
"C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\gthruster64\gthruster64-launcher.exe" %command%
```

</details>

<details>
<summary><b>Updating and uninstalling</b></summary>

To update, unpack the new release and run its `gthruster64-launcher.exe`. Your settings are kept. With `update_repo=mgsmeris/gthruster64` in `launcher.cfg`, the launcher looks for new releases itself and asks before it installs one.

To uninstall, close Steam and run `GarrysMod\gthruster64\uninstall.cmd`. It removes the folder and its part of the launch option.

</details>

### Files from AMD and NVIDIA

FSR and frame generation run on three DLLs made by AMD, DLAA on one made by NVIDIA. When one of them is missing and DirectX 12 mode is on, the launcher stops its countdown and shows the names, the size, the maker and a link to the license. It downloads nothing until you press **Download**. With **Not now** the game starts as usual, without those options. It asks again when a new release needs other files, and you can start the download under **Settings** at any time.

The files come from AMD's and NVIDIA's own GitHub pages, and go into `GarrysMod\gthruster64\bin\win64`. The launcher checks the size, the SHA-256 hash and the signature of each one before it is used. A file that is already there and right is not downloaded again. On each start the launcher checks them again: one that is not the expected version is renamed to `.unlisted`, and the game does not load it.

Uninstalling removes them too.

### After a Garry's Mod update

Each release is tied to the game version it was tested with. When the game changes, the launcher starts it in safe mode until a matching release exists: nothing is installed in the game and the overlay stays closed. What remains is the log, with a line for each crash, freeze or fatal engine error.

## Settings

Press **Settings** in the launcher window. Every part has its own checkbox, and **Use recommended** brings the defaults back.

<p align="center"><img src="assets/readme/launcher-settings.png" alt="The settings screen with checkboxes grouped by Lua, engine, files, materials, DirectX 12, models, game and reports"></p>

| Setup | What to tick | For |
|---|---|---|
| **Recommended** | The defaults | Everyone. The game keeps its own renderer and DLLs |
| **Everything** | Every box except **Reuse entity baselines** and **Extra log reports** | Close to the setup in the charts above, which also had `shaderapi_occluded_props=1` and `shaderapi_instanced_props=1` in the options file and render distance step 1 in the video options. Faster, but still has [open bugs](#known-problems) |

<details>
<summary><b>All settings</b></summary>

You can also edit `GarrysMod\gthruster64\gthruster-options.txt`, where `1` is on and `0` is off. Changes apply at the next start. Settings marked † are new in 0.2.84 or 0.2.85, and nobody has checked them in the game yet. Those of 0.2.84 pass the offline tests. Rows marked "file only" have no checkbox.

**Lua**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| LuaJIT 2.1 | Runs Lua scripts on a newer LuaJIT | On | `lua_vm` |
| Faster ents.GetAll and traces | Builds their result tables directly | On | `ents_getall`, `trace_results` |
| Faster entity searches † | `ents.FindByClass` and `Entity:GetClass` wait less for memory | On | `ents_find` |
| Lighter script calls † | Polygons, traces and entity fields read in fewer steps | On | `lua_c_calls` |
| Larger Lua compiler limits | More scripts stay compiled at once | On | `jit_limits`, `gc_udata_move` |
| Type checks in compiled code † | Compiled Lua answers `isstring`, `istable` and three more itself; file only | Off | `jit_type_checks` |
| Calls with many targets † | `hook.Call` with many hooks is compiled once for all of them; file only | Off | `jit_many_targets` |
| Entity checks in compiled code † | Compiled Lua makes the common entity and vector calls itself; file only | Off | `jit_entity_calls` |
| Lua garbage collection thread | Second thread, needs LuaJIT 2.1 | Off | `gc_worker` |

**Engine**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| More worker threads | Engine jobs use all CPU cores | On | `worker_pool` |
| Reuse large memory blocks | Fewer slow allocations | On | `large_block_allocator` |
| Lighter engine profiler | The stutter report costs less time | On | `fast_profiler` |
| Responsive loading screen | Window responds, bar shows real progress | On | `loading_responsive`, `loading_bar` |
| New map loading | Map files read on worker threads | Off | `engine_load`, `load_frames` |
| New frame loop | Work done during the frame limit | Off | `engine_frame`, `pass_jobs` |
| Faster prop lighting on load | Static prop lighting on all cores | Off | `prop_lighting_threads` |
| Faster prop lighting in play † | Props seen for the first time are lit on several cores; needs the row above | Off | `prop_lighting_team` |
| Shorter freeze after loading | Static props are not lit a second time | On | `prop_lighting_once` |

**Files**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| File caching | Maps you played load from memory. The first three keys work with the game's own file system only, the last with ours only | On | `lookup_cache`, `loading_readahead`, `pack_cache`, `lua_files_ahead` |
| Smoother addon downloads † | No waiting for Steam, addon files read ahead | On | `workshop_progress`, `sql_file_checks` |
| Use our filesystem_stdio.dll | Our file system, with its own file caching and background reads | Off | `mod_filesystem` |
| Faster file lookups † | Remembers which names are missing from a folder. Needs our filesystem_stdio.dll; other programs cannot rename or delete folders the game looked into while it runs, loose addons excepted; file only | On | `fs_lookup_cache` |
| Use our datacache.dll | Needs the file system above | Off | `mod_datacache` |

**Materials and textures**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| Render thread | Draw calls run on their own thread | On | `render_thread` |
| Faster textures and materials | Low-res first, faster lookups and PNG/JPG, decoded pictures kept on disk | On | `texture_lowres`, `material_cache`, `image_resize`, `picture_store` |
| Use our materialsystem.dll | Materials load on worker threads | Off | `mod_materialsystem` |
| Faster text drawing | Font cache searches inline | Off | `vgui_glyph_lookup` |
| Shorter freezes on new fonts † | Drawn text is kept when an addon makes a font | On | `vgui_font_cache` |
| New fonts drawn ahead † | Text in addon fonts without hinting is drawn on another thread before it is shown | Off | `vgui_font_ahead` |
| Smoother spawn menu | Model icons load over several frames | On | `spawn_menu` |

**DirectX 12 renderer**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| DirectX 12 | Instead of DirectX 9 | Off | `shaderapi_d3d12`, `mod_shaderapi` |
| Finer mip levels | More texture detail at a distance | Off | `gfx_mip_bias` |
| Anti-aliasing | Smooth edges, the HUD stays sharp | Off | `gfx_aa` |
| Better flashlight shadows | 2048-pixel shadow maps | Off | `gfx_shadow_res` |
| Soft shadow edges | Filtered flashlight shadow edges | Off | `gfx_soft_shadows` |
| Ambient occlusion | Darker corners and creases | Off | `gfx_ssao` |
| Film-style HDR | A film tone curve on HDR maps | Off | `gfx_hdr_tonemap` |
| Less flicker far away | Stops distant surfaces fighting | Off | `gfx_reversed_z` |
| HDR output | For HDR monitors with Windows HDR on | Off | `gfx_hdr_output` |
| Generated frames (FSR) | A picture made by AMD's FSR frame generation between two frames of the game; set in the game's Advanced video options | Off | `gfx_frame_generation` |

**Models**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| Faster model building | Less stutter when models spawn; for the game's own studiorender.dll only | On | `model_staging` |
| Face animation on the GPU | Flex on the graphics card; needs DirectX 12 | Off | `gfx_gpu_flex` |
| Use our studiorender.dll | Needs our materialsystem.dll | Off | `mod_studiorender` |

**Game**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| Threaded animation † | Bone setup on worker threads | On | `threaded_bones`, `pose_buffers` |
| Lighter particle threading | Less waiting around the particle simulation | On | `particle_jobs` |
| Faster animated materials | No draw state changes to see if a model is see-through. Needs our materialsystem.dll; file only | On | `translucency_proxies` |
| Faster traces and triggers | Searches for nearby entities skip empty space | On | `voxel_bitmap` |
| Faster lighting | Lights out of view skipped, faster terrain shadows | On | `light_cache`, `light_styles`, `disp_shadows`, `disp_shadow_cut` |
| Faster dynamic lights † | Less work to find and light the surfaces they reach | On | `light_marks`, `light_blocks`, `light_blocks_team` |
| Faster world drawing † | Walls, water and entities in view are found in fewer steps | On | `tree_walks`, `depth_fill`, `leaf_system` |
| Faster physics math | Same results, less time | On | `physics_isqrt` |
| Player model crash fix | For models a server's addon broke | On | `ik_lock_check` |
| Lighter server updates † | Less work when many entities come into view | On | `packet_delta_merge`, `packet_weapon_fields`, `packet_interp_time`, `packet_ammo_limits`, `packet_saved_references`, `packet_read_ahead`, `packet_baseline_ahead` |
| Reuse entity baselines | Fewer allocations per server update | Off | `packet_baseline_blocks` |
| Faster entity updates † | Less waiting for memory with many players and props | On | `client_value_history`, `client_nearest_player`, `client_entity_lookups`, `client_prediction_copy` |
| Complete world and decals | Nothing left out in views with many surfaces | On | `full_batches` |
| Faster static props | No work for props hidden behind buildings. Needs our studiorender.dll; file only | On | `prop_pass` |
| Lighter addon mounts | Only models that changed are reloaded | Off | `model_refresh` |

**Reports**

| Setting | What it does | Default | Keys in the file |
|---|---|:---:|---|
| Record sessions | A report of what was slow; F9 marks a bad moment | On | `session_recording` |
| Extra log reports | JIT, file and shadow statistics; slows the game | Off | `diag_jit`, `diag_file_opens`, `shadow_stats`, `long_frame_stacks` |

A few more switches exist only in the file, each with a comment that explains it.

</details>

<details>
<summary><b>Launcher options in <code>launcher.cfg</code></b></summary>

| Key | Default | Effect |
|---|:---:|---|
| `show_window` | 1 | `0` starts the game without the 3-second window |
| `overlay` | 1 | `0` turns off the overlay and the F10 benchmark |
| `update_check` | 1 | `0` turns off update checks |
| `update_repo` | empty | The GitHub repository to check, as `owner/name` |
| `files_declined` | none | Written by **Not now** for the files from AMD and NVIDIA. Delete the line to be asked again |

</details>

### Video options in the game

With DirectX 12 and our material system on, **Options > Video > Advanced** gets extra rows for anti-aliasing, HDR output, generated frames, render distance, ambient occlusion, soft shadows and more. Each anti-aliasing method has a coloured background that shows how heavy it is for the graphics card.

#### Generated frames

Between two frames of the game, AMD's FSR frame generation can show a picture it makes from them. Motion looks smoother. The game does not run faster: its own frames are held to just under half the monitor's refresh rate, and input comes a little later. Edges around moving players, vehicles and hands can smear.

It needs a monitor of 100 Hz or more, a game that reaches 60 fps without it, DirectX 12 with our material system, and about 300 MB of graphics memory. If you turn it on in the game, it starts the next time you start the game, unless the game was started with it on. All fps figures stay those of the game's own frames; generated pictures are counted separately. It has not been tested in the game yet.

## Find out what is slow

<table>
<tr>
<td width="38%" valign="top"><img src="assets/readme/overlay.png" alt="Overlay with framerate, a frame time graph and the render thread's work"></td>
<td valign="top">

| Key | What it does |
|:---:|---|
| **F6** | Shows or hides the overlay |
| **F9** | Marks a moment that felt bad |
| **F10** | Starts and stops a benchmark |

The overlay needs windowed or borderless mode. Every session also ends with a report in `gthruster64\sessions`, and benchmarks go to `gthruster64\captures`. Open the `.html` file in a browser.

</td>
</tr>
</table>

<p align="center"><img src="assets/readme/report.png" alt="Session report with median and p99 frame times over a minute and the time per stage"></p>
<p align="center"><sub>Overlay and report are shown with made-up example data.</sub></p>

Recordings stay on your PC and nothing is sent anywhere. They hold the map's name and the file names of addons, but no player names, SteamIDs, chat or server address.

## Anti-cheat and multiplayer

gThruster64 loads a DLL into the game and changes engine code in memory. Cheats do that too, and anti-cheat software may not see the difference.

| Kind | What to know |
|---|---|
| **VAC** | The risk has not been assessed. Nobody can promise you it is safe |
| **Server anti-cheats** | Some servers run their own and may kick or ban you. Ask the staff first |
| **Antivirus** | A program that loads a DLL into another one can trigger a warning |

It gives no advantage in play, leaves the behaviour and data of Lua scripts alone, and makes no attempt to hide. If you don't want the risk, use it in single player and pick **Start without gThruster64** for everything else.

## How it works

The launcher starts the game paused, loads one DLL before any game code runs, and lets it continue. From there the module patches the engine in memory and sends the game to our versions of its DLLs.

```mermaid
flowchart LR
    Steam([Steam: Play]) --> Launcher
    Launcher -->|checks files and game version| Module

    subgraph Game["Garry's Mod"]
        Module[gThruster64 module]
        Module -->|swaps the VM| Lua[LuaJIT 2.1]
        Module -->|patches| Engine[engine and client]
        Module -->|redirects| DLLs[our engine DLLs]
        DLLs --> Render[Direct3D 12 renderer]
        DLLs --> Stream[background file streaming]
    end

    Module -->|frame data| Tool[overlay and reports]

    style Module fill:#e8780c,stroke:#e8780c,color:#fff
    style Render fill:#1f6fd0,stroke:#1f6fd0,color:#fff
```

| Replaced DLL | What ours does differently |
|---|---|
| `materialsystem.dll` | Loads materials and textures on worker threads and records each frame for the render thread |
| `shaderapidx9.dll` | Draws with Direct3D 12 and translates the game's old shaders to Shader Model 5 |
| `studiorender.dll` | Skins models and moves faces on the graphics card, and builds meshes on worker threads |
| `datacache.dll` | Reads model, collision and animation data in the background |
| `filesystem_stdio.dll` | Reads files in the background and indexes archives and addons once |

They live in `GarrysMod\gthruster64\bin\win64`. The game's own files stay as they are, so Steam's file check has nothing to repair.

<details>
<summary><b>How a patch stays safe</b></summary>

1. The launcher hashes the game's binaries. An unknown version starts in safe mode.
2. Each patch compares the original bytes before it writes, and logs why if it declines.
3. Our DLLs carry the hashes of the game version they were made for. If one differs, the game loads its own DLL.
4. A rewrite has to give the same results as the original. The tests load the real game DLLs and compare the two. Where a rewrite meets a case it doesn't cover, it calls the original.

</details>

<details>
<summary><b>Lua</b></summary>

Garry's Mod reaches its Lua VM only through exported `lua_*` functions. The module redirects those exports to its own LuaJIT before the first Lua state exists. The vendored copy carries Facepunch's changes to the language, such as `//` comments, and visits string keys in `pairs()` in the same order as the game does.

The collector had one step that could not be split, and `Vector` and `Angle` objects made it long. Objects that need no finalizer now sit on their own list, which took that step from 13 to 15 ms down to 0.001 ms in the offline test.

One rule holds everywhere: only one thread is inside a Lua state at a time. gThruster64 never injects, wraps or changes scripts.

</details>

<details>
<summary><b>Rendering</b></summary>

The game thread records a frame into a queue and the render thread plays it on Direct3D 12. Runs of plain draws are split over up to four workers, each with its own command list and its own copy of the shader DLL's state.

Garry's Mod ships compiled Shader Model 1 to 3 code, which Direct3D 12 does not accept. gThruster64 translates it to HLSL and compiles that to Shader Model 5. All 349,969 different SM2 and SM3 shaders found in the game's files compile. In a test of 2,000 pixel shaders, the pixels matched Direct3D 9 in every one, given the constant range that materials normally use.

Direct3D 12 has no device reset. A new resolution resizes the swap chain and the few render targets that follow the screen size, and leaves everything else loaded.

</details>

<details>
<summary><b>Memory and files</b></summary>

Source sends every memory block over 2 KB to the Windows heap, which gets slow when several threads ask at once. The module serves blocks up to 4 MB from 44 size classes, each with its own short lock.

During a map load, the module notes which parts of which files are read. The next load reads them ahead on other threads. Compressed files inside a map are unpacked once and kept until the load is done.

</details>

## Build it yourself

You need Visual Studio with the C++ desktop workload, a Windows SDK with the Direct3D 12 headers, the .NET 10 SDK and Git. Run these from the repository root.

Get the [Source SDK 2013 Community Edition](https://github.com/Nbc66/source-sdk-2013-ce), at the commit this project uses:

```powershell
git clone https://github.com/Nbc66/source-sdk-2013-ce.git sdk2013
```

```powershell
git -C sdk2013 checkout de3c38e
```

Build the tool, then everything native:

```powershell
dotnet build gthruster64.csproj -c Release
```

```powershell
.\native\build.cmd
```

Make a package in `release\`, once the tests below have passed:

```powershell
.\native\package.cmd
```

<details>
<summary><b>Optional SDKs, releases and tests</b></summary>

| Optional | Put it in | Gives you |
|---|---|---|
| NVIDIA [DLSS SDK](https://github.com/NVIDIA/DLSS) | `third_party\nvidia-dlss\` | DLAA |
| AMD [FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), the contents of `Kits\FidelityFX` | `third_party\amd-fsr\` | FSR, generated frames |

The packages contain our `g64dlaa.dll`, `g64fsr.dll` and `g64framegen.dll`, but not the DLLs of NVIDIA and AMD. [dependencies.txt](native/launcher/dependencies.txt) names those, with their addresses and hashes, and the launcher downloads them. For a new SDK version, put its files into `third_party`, change the tag in [gen-dependencies.ps1](native/gen-dependencies.ps1) and run it. `package.cmd` stops when the list and the files in `third_party` differ. GitHub builds with AMD's headers only, so its releases have FSR and generated frames, but no DLAA.

To install a local package without downloading what you already have, name the folders with the files after the game folder:

```powershell
.\release\gthruster64\gthruster64-launcher.exe --install-to "<GarrysMod>" third_party\amd-fsr\signedbin third_party\nvidia-dlss\lib\Windows_x86_64\rel
```

Every package raises the number in [release-version.txt](release-version.txt). A push to `main` with a number that has no release yet makes GitHub [build and publish one](.github/workflows/release.yml), without debug files.

`package.cmd` stops unless the DLLs belong to the present sources and all tests passed with them. It records the game installed on your PC as the tested version, which turns the features on for it. After a Garry's Mod update it asks for `package.cmd newgame`. The copies in [native/tested-builds/](native/tested-builds/) have to be committed, because GitHub builds with them.

The tests compare the game's own code with the rewrites and need Garry's Mod in the default Steam folder. The programs end up in `native\obj`. Build everything first, then the tests, then run them:

```powershell
.\native\build.cmd
```

```powershell
.\native\build-tests.cmd
```

```powershell
.\native\run-tests.cmd
```

`run-tests.cmd` prints PASS, FAIL or SKIPPED for each test and keeps each test's output in `native\obj\test-logs`. `run-tests.cmd selftest` runs one test.

- `selftest` needs a list of call sites, which `bin\Release\net10.0-windows\gthruster64.exe gcsites` writes once.
- `shadertest` and `shadereq` need `G64_SHADER_CORPUS` set to a folder made by `native\shadercorpus.py`. Without it they are skipped.

| Test | Checks |
|---|---|
| `selftest` | Every engine patch: same results, clean removal, refusal on unknown code |
| `vmdiff` | Our Lua VM against the game's |
| `sa12test`, `drawtest` | The renderer, and parallel recording against one thread, pixel for pixel |
| `srdrawtest` | Model drawing, inline against parallel recording |
| `matsystemtest`, `srtest`, `fstest`, `dctest` | The engine DLLs through the game's own interfaces |

</details>

<details>
<summary><b>Where to find what</b></summary>

| Folder | Contents |
|---|---|
| [native/](native/) | The module in the game, one header per feature, and its tests |
| [native/launcher/](native/launcher/) | Launcher, installer and default options |
| [native/engine/](native/engine/) | Frame loop, map loading and the engine's hot functions |
| [native/matsys/](native/matsys/), [native/sa12/](native/sa12/), [native/render/](native/render/) | Material system, Direct3D 12 shader API, texture library |
| [native/sr/](native/sr/), [native/dc/](native/dc/), [native/fs/](native/fs/), [native/stream/](native/stream/) | Models, data cache, file system, background reads |
| [native/session/](native/session/) | Session recording |
| [third_party/luajit/](third_party/luajit/) | LuaJIT 2.1 with the Garry's Mod changes |
| [the repository root](gthruster64.csproj) | C# tool: overlay, benchmarks and reports |

Comments in the code and in the options file name design notes under `docs/`. Those are working notes and are not part of the repository.

</details>

### Contributing

Logs and measurements from other hardware and other servers help most. For code: measure first, keep the behaviour identical, check the original bytes before patching, and add a switch and an offline test. Changes that hide gThruster64 from anti-cheat software are not accepted.

## Known problems

- DirectX 12 and our DLLs are unfinished. If something looks wrong or crashes, turn off **DirectX 12** and the **Use our ... .dll** boxes first.
- **Use our studiorender.dll** needs our material system. On its own, models are not drawn or the game closes.
- Draws of the interface keep part of a frame off the parallel workers. In one session on a busy server, 19 to 36 % of the draws went to them.
- The game has started itself again after closing a few times, without gThruster64. The cause is unknown.
- Linux, macOS, the 32-bit game and dedicated servers are not supported.

## Troubleshooting

| Problem | Try this |
|---|---|
| The launcher window never appears | Check the launch option in Steam, and that `show_window` is `1` in `launcher.cfg` |
| "safe mode (features off)" | Garry's Mod was updated. Wait for a matching release |
| "The module or a DLL it loads is missing or damaged" | Antivirus software may have removed a file. Restore it or reinstall |
| The game crashes | Use **Start without gThruster64**. If that works, turn settings off until you find the one responsible |
| The overlay is not visible | Use windowed or borderless mode and press F6 |
| Textures look soft for a moment | Large textures load small first. Turn off **Faster textures and materials** if it bothers you |

For a [bug report](https://github.com/mgsmeris/gthruster64/issues), add your version, `gthruster64-dll.log` and `launcher.log` from `GarrysMod\gthruster64`. Read them first: they can contain your Windows user name.

For help or a question, join the [Discord server](https://discord.gg/yP444R6JHj).

## Questions

<details>
<summary><b>Does Steam's "Verify integrity of game files" remove it?</b></summary>

No. Steam repairs the game's own files, and gThruster64 never changes those.

</details>

<details>
<summary><b>Do my addons still work?</b></summary>

They should. The Lua VM is tested against the game's own for matching results. If an addon misbehaves, turn off **LuaJIT 2.1** and please report it.

</details>

<details>
<summary><b>When does it not help?</b></summary>

When your graphics card is the limit, for example at very high resolutions, when a single addon does far too much work, or when the server itself is slow. gThruster64 only runs on your PC.

</details>

<details>
<summary><b>Should I turn on DirectX 12?</b></summary>

If you like trying things, yes: the charts above were recorded with it. Turn on our DLLs with it. For a setup you never have to think about, stay with the defaults for now.

</details>

## License

gThruster64 is released under the [BSD 3-Clause License](LICENSE). LuaJIT keeps its [MIT license](third_party/luajit/COPYRIGHT). The interface headers in [native/sa12/gmod/](native/sa12/gmod/) are adapted from Valve's and remain under Valve's copyright.

Our license does not cover the work of AMD and NVIDIA. The FSR files are Copyright (C) Advanced Micro Devices, Inc. and come under [AMD's license](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/blob/v2.4.0/Kits/FidelityFX/docs/license.md). `nvngx_dlss.dll`, and the part of NVIDIA's DLSS SDK inside a `g64dlaa.dll` you build yourself, come under the [NVIDIA RTX SDKs license](https://github.com/NVIDIA/DLSS/blob/v310.9.16/LICENSE.txt). Packages carry the license texts in `bin\win64`. Neither company sponsors or endorses this project.

Garry's Mod is made by Facepunch Studios and Source by Valve. This project is not affiliated with either.

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo/icon-dark.svg">
    <img src="assets/logo/icon.svg" alt="gThruster64 icon" width="64">
  </picture>
</p>
