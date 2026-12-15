# Distribution: installer, launcher, integrity, updates

## How Steam starts gThruster64

Garry's Mod's Steam launch option is set to

    "<GarrysMod>\gthruster64\gthruster64-launcher.exe" %command%

Steam replaces `%command%` with the game's executable and arguments, so the normal Play button
runs the launcher. The launcher then starts the game itself. Any launch options the user already
had are kept after `%command%`. If another tool already uses `%command%`, the launcher goes just
before it.

Steam rewrites `localconfig.vdf` when it exits, so the installer only edits it while Steam is
closed. The edit covers every account under `Steam\userdata`, and each file is first backed up as
`localconfig.vdf.gthruster64-backup`. While Steam is running, the installer instead copies the
launch option to the clipboard and tells the user where to paste it.

## Files (all inside the Garry's Mod folder)

| File | What it is |
|---|---|
| `gthruster64\gthruster64-launcher.exe` | the launcher and installer (native, no runtime needed) |
| `gthruster64\gthruster64-ingame.dll` | the module |
| `gthruster64\uninstall.cmd` | runs `gthruster64-launcher.exe --uninstall` |
| `gthruster64\gthruster-options.txt` | the feature switches; the user's file, not checked |
| `gthruster64\launcher.cfg` | `update_repo=owner/name`, `update_check`, `show_window` |
| `gthruster64\manifest.txt` | `sha256 size path` of every shipped file |
| `gthruster64\pristine\` | a second copy of every shipped file, for repairs |
| `gthruster64\tested-builds.txt` | hashes of the game binaries each release was tested on |
| `gthruster64\version.txt` | the release version |
| `gthruster64\launcher.log`, `gamehash-cache.txt` | the launcher's log and its hash cache |

No game file is replaced. Steam's "Verify integrity of game files" restores the game's own files
and leaves this folder alone. The launch option lives in Steam's settings, not in the game's files.

## Launch sequence

1. **Integrity check.** Every file in `manifest.txt` is hashed. A missing or changed file is put
   back from `pristine\` when that copy is right. The running launcher is never rewritten; if it
   is damaged, that is reported. If the module cannot be repaired, the game starts without it and
   the window says to reinstall.
2. **Game build check.** The game binaries are hashed and compared with `tested-builds.txt`: the
   executable, engine, client, server, materialsystem, shaderapidx9, studiorender, lua_shared,
   tier0, vstdlib, datacache, the shader DLLs, filesystem and vphysics. Hashes are cached by size
   and write time, so only changed files are read again.
3. **Safe mode on an unknown build.** If no tested build matches (for example after a GMod
   update), the game starts with `GTHRUSTER64_SAFE_MODE=1`. The module's option reader then
   treats every feature as off, and the module only loads and logs. The in-memory patches would
   also skip themselves on byte mismatches; safe mode covers the parts that depend on structure
   offsets and vtable slots, which byte checks don't catch.
4. **The window.** It shows for 3 seconds with Start now, Settings and Start without gThruster64.
   - Settings lists the switches from `gthruster-options.txt` and pauses the countdown. Save
     writes the file and restarts the countdown.
   - Closing the window starts the game without gThruster64.
   - `show_window=0` skips the window.
5. **Updates.** While the window counts down, the launcher reads the newest GitHub release
   (`update_repo`). A newer one stops the countdown and asks "Install update" or "Not now".
   - Nothing is installed without Install update.
   - The release zip is unpacked with Windows' `tar.exe` and checked against its own manifest
     before any file is replaced.
   - The running launcher is renamed aside, replaced, and its old copy is deleted on the next
     start.
   - The user's options file and `launcher.cfg` are kept; options added in the release are
     appended.
   - The new launcher then continues with the same command.
6. **Start.** With gThruster64 on, a 32-bit `gmod.exe` from `%command%` becomes `gmod_win64.exe`
   in the same folder, with the same arguments (the module is 64-bit). The game is created
   suspended, the module is loaded into it, and the game resumes: the same order as
   `gthruster64 launch`, which lua_vm=1 needs. Started without gThruster64, Steam's command runs
   unchanged. The launcher waits for the game to exit so Steam sees the game running.

## Install and uninstall

- **Install.** Double-click `gthruster64-launcher.exe` in an unpacked release (outside a Garry's
  Mod folder), or run it with `--install`. It finds Garry's Mod through Steam's library folders,
  copies the files and their pristine copies, then asks before setting the launch option.
- **Install files only.** `--install-to <game folder>` copies the files and does not touch the
  launch option. The tests use it.
- **Uninstall.** `uninstall.cmd` (or `--uninstall`) asks, takes the launcher out of the launch
  option and gives the user's own options back (Steam must be closed). Then it removes the folder.

## Releases

`native\package.cmd <version>` (after `build.cmd`):
- builds the launcher;
- copies the shipped files to `release\gthruster64\`;
- records this computer's game binaries as the tested build (`--record-build`);
- writes the manifest;
- zips it as `release\gthruster64-<version>.zip`.

Run it only on a computer where the tests and the in-game checks passed: the recorded build is
the one users are told is tested. A GitHub release needs the zip as an asset and the version as
its tag.

## Tests

`obj\launchertest.exe` (built by `build-tests.cmd`) covers:
- repairs from pristine copies, the running launcher left alone, and damaged pristine copies
  reported;
- manifest paths that cannot leave the folder;
- the game build check and safe mode;
- launch option compose and remove, and `localconfig.vdf` edits with the rest of the file kept;
- the start command (gmod.exe to gmod_win64.exe, arguments passed through, quoting);
- the update consent rule (newer and yes, nothing else);
- the options file rewrite.

Checked by hand in a fake game folder, with `whoami.exe` standing in for the game:
- `--install-to`;
- a launch that repaired a damaged module, chose safe mode and loaded the module before the
  stand-in ran;
- the module logged safe mode;
- the window started the game after 3.3 s.

Not yet tried:
- a real Steam launch through the launch option;
- the installer's edit of the real `localconfig.vdf`;
- the download and install of a real GitHub release (no repository is set yet);
- the window's look (it could not be screenshotted from the build shell).
