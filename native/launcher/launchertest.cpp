// Offline tests of the launcher's logic (launcher_core.h): integrity repair, the game build
// check, Steam launch option edits, the start command and the update consent rule. Everything
// happens in a temporary folder; Steam's own files and the game are not touched.
#include "launcher_core.h"
#include <shellapi.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "shell32.lib")

using namespace gtl;

static int g_fail = 0;
static void Check(bool ok, const char* what, const std::string& detail = "")
{
    printf("  %s  %s%s%s\n", ok ? "PASS" : "FAIL", what, detail.empty() ? "" : ": ", detail.c_str());
    if (!ok) g_fail++;
}

static std::wstring TempDir()
{
    wchar_t t[MAX_PATH]; GetTempPathW(MAX_PATH, t);
    std::wstring d = Join(t, L"gthruster64-launchertest-" + std::to_wstring(GetCurrentProcessId()));
    MakeDirs(d);
    return d;
}
static void RemoveTree(const std::wstring& d)
{
    std::wstring from = d + L'\0';
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE; op.pFrom = from.c_str(); op.fFlags = FOF_NO_UI;
    SHFileOperationW(&op);
}

static bool HasOption(const std::vector<Option>& options, const char* key, bool on)
{
    for (auto& o : options) if (o.key == key) return o.on == on;
    return false;
}

int main()
{
    std::wstring tmp = TempDir();
    printf("launchertest\n");

    // ---- integrity: a damaged and a missing file come back from pristine\; the
    // running launcher is never rewritten; a file whose pristine copy is also bad is reported
    {
        std::wstring root = Join(tmp, L"install");
        std::vector<std::wstring> files = { L"gthruster64-ingame.dll", L"gthruster64-launcher.exe", L"data\\extra.bin" };
        for (auto& f : files) WriteAll(Join(root, f), "content of " + Narrow(f));
        auto m = MakeManifest(root, files);
        WriteAll(Join(root, L"manifest.txt"), ManifestText(m));
        for (auto& f : files) CopyOver(Join(root, f), Join(Join(root, L"pristine"), f));
        auto r0 = CheckAndRepair(root, L"gthruster64-launcher.exe");
        Check(r0.ok == 3 && r0.repaired.empty() && r0.broken.empty(), "intact files pass the integrity check");
        WriteAll(Join(root, L"gthruster64-ingame.dll"), "changed by Steam's verify");
        DeleteFileW(Join(root, L"data\\extra.bin").c_str());
        auto r1 = CheckAndRepair(root, L"gthruster64-launcher.exe");
        Check(r1.repaired.size() == 2 && r1.broken.empty() && Sha256File(Join(root, L"gthruster64-ingame.dll")) == m[0].sha,
              "a changed and a missing file are restored from pristine", std::to_string(r1.repaired.size()) + " repaired");
        WriteAll(Join(root, L"gthruster64-launcher.exe"), "damaged launcher");
        auto r2 = CheckAndRepair(root, L"gthruster64-launcher.exe");
        Check(r2.broken.size() == 1 && r2.broken[0] == L"gthruster64-launcher.exe", "the running launcher is reported, not rewritten");
        WriteAll(Join(root, L"gthruster64-ingame.dll"), "bad");
        WriteAll(Join(Join(root, L"pristine"), L"gthruster64-ingame.dll"), "also bad");
        auto r3 = CheckAndRepair(root, L"gthruster64-launcher.exe");
        bool dllBroken = false;
        for (auto& b : r3.broken) dllBroken |= b == L"gthruster64-ingame.dll";
        Check(dllBroken, "a file with a bad pristine copy is reported as damaged");
        auto bad = ReadManifest(Join(root, L"manifest.txt"));
        WriteAll(Join(root, L"evil.txt"), "0000000000000000000000000000000000000000000000000000000000000000 1 ..\\outside.txt\n");
        Check(ReadManifest(Join(root, L"evil.txt")).empty() && bad.size() == 3, "manifest paths cannot leave the install folder");
        Check(!r0.manifestMissing, "an intact install has its manifest");
        DeleteFileW(Join(root, L"manifest.txt").c_str());
        auto r4 = CheckAndRepair(root, L"gthruster64-launcher.exe");
        BuildCheck testedBuild;
        testedBuild.known = true;
        testedBuild.build = "x";
        Check(r4.manifestMissing && StartStatus(r4, testedBuild, true).find(L"manifest.txt is missing") != std::wstring::npos,
              "a missing manifest is reported, not taken for an intact install");
    }

    // ---- game build: a known build matches; a changed binary means safe mode; the hash cache
    // follows size and write time
    {
        std::wstring game = Join(tmp, L"game");
        for (auto& rel : GameBinaries()) WriteAll(Join(game, rel), "binary " + Narrow(rel));
        BuildHashes h(Join(tmp, L"cache.txt"));
        std::string tested = BuildBlock(game, "test-build", h);
        WriteAll(Join(tmp, L"tested-builds.txt"), "# tested\n" + tested);
        auto builds = ReadTestedBuilds(Join(tmp, L"tested-builds.txt"));
        BuildHashes h2(Join(tmp, L"cache.txt"));
        auto c1 = CheckGameBuild(game, builds, h2);
        Check(c1.known && c1.build == "test-build", "the tested game build is recognised");
        Sleep(20);
        WriteAll(Join(game, L"bin\\win64\\engine.dll"), "engine after a GMod update");
        BuildHashes h3(Join(tmp, L"cache.txt"));
        auto c2 = CheckGameBuild(game, builds, h3);
        Check(!c2.known && c2.changed.size() == 1 && c2.changed[0] == L"bin\\win64\\engine.dll",
              "an updated game binary is found (safe mode)", c2.changed.empty() ? "" : Narrow(c2.changed[0]));
        auto c3 = CheckGameBuild(game, {}, h3);
        Check(!c3.known && c3.listMissing && !c2.listMissing, "no tested builds listed: safe mode");
        const std::wstring noList = StartStatus({}, c3, true), updated = StartStatus({}, c2, true);
        Check(noList.find(L"list of tested game builds is missing") != std::wstring::npos && noList.find(L"was updated") == std::wstring::npos &&
              updated.find(L"was updated") != std::wstring::npos, "a missing list of tested builds is not called a game update");
    }

    // ---- Steam launch option
    {
        std::wstring L = L"C:\\Games\\GarrysMod\\gthruster64\\gthruster64-launcher.exe";
        std::wstring q = L"\"" + L + L"\" %command%";
        Check(ComposeLaunchOption(L"", L) == q, "empty launch option becomes the launcher");
        Check(ComposeLaunchOption(L"-dxlevel 95 +mat_queue_mode 2", L) == q + L" -dxlevel 95 +mat_queue_mode 2", "the user's options follow %command%");
        Check(ComposeLaunchOption(L"PROTON_X=1 %command% -console", L) == L"PROTON_X=1 " + q + L" -console", "an existing %command% keeps its place");
        Check(ComposeLaunchOption(q + L" -console", L) == q + L" -console", "setting it twice changes nothing");
        Check(RemoveLaunchOption(q).empty(), "uninstall leaves an empty launch option");
        Check(RemoveLaunchOption(q + L" -dxlevel 95") == L"-dxlevel 95", "uninstall gives back the user's options");
        Check(RemoveLaunchOption(L"PROTON_X=1 " + q + L" -console") == L"PROTON_X=1 %command% -console", "uninstall keeps another wrapper's %command%");
        // Steam's registry entry has the folder in lower case, Explorer and uninstall.cmd as it is on the disk
        const std::wstring lower = L"c:\\program files (x86)\\steam\\steamapps\\common\\GarrysMod\\gthruster64\\gthruster64-launcher.exe";
        const std::wstring onDisk = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\gthruster64\\gthruster64-launcher.exe";
        const std::wstring one = L"\"" + lower + L"\" %command% -console";
        Check(RemoveLaunchOption(one) == L"-console" && RemoveLaunchOption(L"\"" + onDisk + L"\" %command% -console") == L"-console",
              "uninstall finds the launcher in every spelling of its folder");
        Check(ComposeLaunchOption(L"\"" + onDisk + L"\" %command% -console", lower) == one, "another spelling of the launcher is replaced, not joined by a second one");
        Check(ComposeLaunchOption(L"\"" + onDisk + L"\" \"" + lower + L"\" %command% -console", lower) == one, "an option with the launcher twice names it once again");
        Check(RemoveLaunchOption(L"%command% -novid") == L"%command% -novid" && RemoveLaunchOption(L"\"C:\\my tools\\wrap.exe\"  %command%") == L"\"C:\\my tools\\wrap.exe\"  %command%",
              "uninstall leaves an option without the launcher alone");

        std::string vdf =
            "\"UserLocalConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n"
            "\t\t\t\t\"apps\"\n\t\t\t\t{\n"
            "\t\t\t\t\t\"220\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"-novid\"\n\t\t\t\t\t}\n"
            "\t\t\t\t\t\"4000\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LastPlayed\"\t\t\"1700000000\"\n\t\t\t\t\t\t\"cloud\"\n\t\t\t\t\t\t{\n\t\t\t\t\t\t\t\"last_sync_state\"\t\t\"synchronized\"\n\t\t\t\t\t\t}\n\t\t\t\t\t}\n"
            "\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n\t\"friends\"\n\t{\n\t\t\"4000\"\n\t\t{\n\t\t\t\"name\"\t\t\"x\"\n\t\t}\n\t}\n}\n";
        std::string got, text = vdf;
        Check(VdfAppLaunchOptions(text, "4000", &got, nullptr) && got.empty(), "localconfig: Garry's Mod without a launch option");
        std::string want = Narrow(q);
        Check(VdfAppLaunchOptions(text, "4000", nullptr, &want), "localconfig: launch option added");
        std::string back, other;
        VdfAppLaunchOptions(text, "4000", &back, nullptr);
        VdfAppLaunchOptions(text, "220", &other, nullptr);
        Check(back == want && other == "-novid", "localconfig: read back with escapes; other games unchanged", back);
        Check(text.find("\"name\"\t\t\"x\"") != std::string::npos && text.find("last_sync_state") != std::string::npos, "localconfig: the rest of the file is kept");
        std::string empty;
        VdfAppLaunchOptions(text, "4000", nullptr, &empty);
        VdfAppLaunchOptions(text, "4000", &back, nullptr);
        Check(back.empty(), "localconfig: launch option replaced");
        std::string noApp = "\"UserLocalConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n\t\t\t\t\"apps\"\n\t\t\t\t{\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n";
        Check(VdfAppLaunchOptions(noApp, "4000", nullptr, &want) && VdfAppLaunchOptions(noApp, "4000", &back, nullptr) && back == want,
              "localconfig: an app block is added when Garry's Mod has none");
        std::string noApps = "\"UserLocalConfigStore\"\n{\n}\n";
        Check(!VdfAppLaunchOptions(noApps, "4000", nullptr, &want), "localconfig without an apps block is left alone");
    }

    // ---- start command: %command% with the 32-bit gmod.exe becomes gmod_win64.exe when on
    {
        std::wstring game = Join(tmp, L"game");
        WriteAll(Join(game, L"gmod.exe"), "32");
        WriteAll(Join(game, L"gmod_win64.exe"), "64");
        auto a = SplitArgs((L"launcher.exe \"" + Join(game, L"gmod.exe") + L"\" -steam +connect \"1.2.3.4:27015\"").c_str());
        GameCommand c{ a[1], { a.begin() + 2, a.end() } };
        Check(GameExecutable(c, true) == Join(game, L"gmod_win64.exe"), "gThruster64 on: the 64-bit game starts");
        Check(GameExecutable(c, false) == Join(game, L"gmod.exe"), "gThruster64 off: Steam's command as given");
        std::wstring cl = CommandLine(GameExecutable(c, true), c.args);
        auto back = SplitArgs(cl.c_str());
        Check(back.size() == 4 && back[3] == L"1.2.3.4:27015" && back[1] == L"-steam", "arguments pass through unchanged", Narrow(cl));
        auto tricky = SplitArgs(CommandLine(L"C:\\a b\\x.exe", { L"say \"hi\"", L"C:\\dir with space\\" }).c_str());
        Check(tricky.size() == 3 && tricky[1] == L"say \"hi\"" && tricky[2] == L"C:\\dir with space\\", "quotes and trailing backslashes survive");
    }

    // ---- the launcher's own arguments: a second launcher in front of the game is not the game
    {
        const std::wstring exe = L"C:\\Games\\GarrysMod\\gmod.exe";
        const GameCommand once = ReadGameCommand({ L"gthruster64-launcher.exe", exe, L"-steam" });
        const GameCommand twice = ReadGameCommand({ L"gthruster64-launcher.exe", L"c:\\games\\garrysmod\\gthruster64\\GThruster64-Launcher.exe", exe, L"-steam" });
        Check(once.exe == exe && once.args.size() == 1 && twice.exe == exe && twice.args.size() == 1 && twice.args[0] == L"-steam", "the game command is found behind a second launcher");
        Check(ReadGameCommand({ L"gthruster64-launcher.exe" }).exe.empty(), "started by hand there is no game command");
    }

    // ---- updates: installed only when newer and the user said yes
    {
        Check(CompareVersions("v1.2.10", "1.2.9") > 0 && CompareVersions("1.0", "1.0.0") == 0 && CompareVersions("0.9", "1.0") < 0, "version order");
        Check(!ShouldInstallUpdate("1.0.0", "1.1.0", UserAnswer::None), "no answer: no update");
        Check(!ShouldInstallUpdate("1.0.0", "1.1.0", UserAnswer::No), "declined: no update");
        Check(ShouldInstallUpdate("1.0.0", "1.1.0", UserAnswer::Yes), "accepted: update");
        Check(!ShouldInstallUpdate("1.1.0", "1.1.0", UserAnswer::Yes) && !ShouldInstallUpdate("1.2.0", "1.1.0", UserAnswer::Yes), "same or older: no update");
    }

    // ---- options: the settings window rewrites switches and keeps everything else
    {
        std::wstring f = Join(tmp, L"opts.txt");
        WriteAll(f, "# comment\nlua_vm=1\nrender_thread=0\nlevel=3x\nlua_vm=0\n");
        auto o = ReadOptions(f);
        Check(o.size() == 3 && !o[0].on, "the last line for a key counts");
        o[0].on = true; o[1].on = true;
        WriteOptions(f, o);
        std::string t; ReadAll(f, t);
        Check(t == "# comment\nlua_vm=1\nrender_thread=1\nlevel=3x\n", "switches rewritten, comments and values kept", t);
        Check(ReadOptionValue(f, "level") == "3x" && ReadOptionValue(f, "lua_vm") == "1" && ReadOptionValue(f, "absent").empty(),
              "a value line is read by its key, a switch line too");
        WriteOptionValue(f, "level", "SMAA");
        WriteOptionValue(f, "gfx_aa_method", "MSAA 4x");
        WriteOptions(f, { { "lua_vm", false } });
        ReadAll(f, t);
        Check(t == "# comment\nlua_vm=0\nrender_thread=1\nlevel=SMAA\ngfx_aa_method=MSAA 4x\n" && ReadOptionValue(f, "gfx_aa_method") == "MSAA 4x",
              "a value line is rewritten in place or appended, and switches written after it leave it alone", t);
    }

    // ---- the Settings screen: every switch named and grouped; Save turns the retired
    // switches off; recommended means the verified performance switches only
    {
        bool named = true;
        for (auto& f : Features()) named &= f.name && *f.name && f.what && *f.what;
        auto st = FeatureStates({ { "lua_vm", true }, { "async_models", true } });
        bool luaOn = false, others = true;
        for (auto& o : st) { if (o.key == "lua_vm") luaOn = o.on; else others &= !o.on; }
        Check(named && st.size() == Features().size() && luaOn && others, "Settings: every switch has a name and a description; missing ones show off");
        auto save = SettingsToSave(st);
        int retiredOff = 0;
        for (auto& o : save) for (const char* r : RetiredSwitches()) retiredOff += o.key == r && !o.on;
        Check(retiredOff == int(RetiredSwitches().size()), "Settings: saving switches the retired switches off");
        bool recOk = true;
        for (auto& o : RecommendedStates())
            for (auto& f : Features()) if (o.key == f.key) recOk &= o.on == f.recommended;
        Check(recOk && RecommendedStates().size() == Features().size(), "Use recommended: the verified switches on, untested ones and reports off");
        // these three start only with a replacement DLL that is off by default: set in the file, not recommended on the screen
        bool offeredAlone = false;
        int underParent = 0;
        for (const char* key : { "prop_pass", "translucency_proxies", "fs_lookup_cache" })
        {
            for (auto& f : Features()) offeredAlone |= Offers(f, key);
            for (auto& d : DependentSwitches())
                if (std::string(d.key) == key) for (auto& f : Features()) underParent += Offers(f, d.parent) && !f.recommended;
        }
        Check(!offeredAlone && underParent == 3, "Settings: a switch that needs one of our DLLs is not recommended without it");
        // a checkbox with several switches: on only when all are on; Save writes every one of them
        auto partial = FeatureStates({ { "light_cache", true }, { "light_styles", true } });
        auto full = FeatureStates({ { "light_cache", true }, { "light_styles", true }, { "disp_shadows", true }, { "disp_shadow_cut", true } });
        bool partialOff = true, fullOn = false;
        for (auto& o : partial) if (o.key == "light_cache") partialOff = !o.on;
        for (auto& o : full) if (o.key == "light_cache") fullOn = o.on;
        int lightingSaved = 0;
        for (auto& o : SettingsToSave(full)) lightingSaved += (o.key == "light_cache" || o.key == "light_styles" || o.key == "disp_shadows" || o.key == "disp_shadow_cut") && o.on;
        Check(partialOff && fullOn && lightingSaved == 4, "Settings: a combined checkbox shows on only with all its switches, and saves all of them");
        // one switch of a group off in the file: a Save that changes another checkbox leaves the group as it is
        {
            const std::wstring mixed = Join(tmp, L"opts-mixed.txt");
            WriteAll(mixed, "lookup_cache=1\nloading_readahead=1\npack_cache=0\nlua_files_ahead=1\ngfx_aa=0\n");
            const auto before = FeatureStates(ReadOptions(mixed));
            auto screen = before;
            for (auto& o : screen) if (o.key == "gfx_aa") o.on = true;
            WriteOptions(mixed, SettingsToSave(screen, before));
            auto kept = ReadOptions(mixed);
            Check(HasOption(kept, "gfx_aa", true) && HasOption(kept, "lookup_cache", true) && HasOption(kept, "loading_readahead", true) &&
                  HasOption(kept, "pack_cache", false) && HasOption(kept, "lua_files_ahead", true), "Settings: Save writes only the checkboxes that were changed");
            for (auto& o : screen) if (o.key == "lookup_cache") o.on = true;
            WriteOptions(mixed, SettingsToSave(screen, before));
            Check(HasOption(ReadOptions(mixed), "pack_cache", true), "Settings: ticking a combined checkbox sets all its switches");
        }
        // nothing changed on the screen: the file stays as it is, blank lines and Windows line ends included
        {
            const std::wstring asIs = Join(tmp, L"opts-as-is.txt");
            const std::string installed = "# switches\r\nlua_vm=1\r\n\r\n# retired\r\nasync_models=0\r\ngfx_view_distance=6\r\nown_key=1\r\n";
            WriteAll(asIs, installed);
            const auto shown = FeatureStates(ReadOptions(asIs));
            WriteOptions(asIs, SettingsToSave(shown, shown));
            std::string after;
            ReadAll(asIs, after);
            Check(after == installed, "Settings: Save without a change leaves the file byte for byte");
        }
        // the layer that translated Direct3D 9 to 12 is gone and nothing reads its switch: it is the user's line, like any the launcher does not know
        std::wstring f = Join(tmp, L"opts2.txt");
        WriteAll(f, "lua_vm=1\nasync_models=1\nrender_d3d12=1\nshaderapi_d3d12=1\n");
        WriteOptions(f, SettingsToSave(RecommendedStates()));
        const auto back = ReadOptions(f);
        Check(HasOption(back, "async_models", false) && HasOption(back, "shaderapi_d3d12", false) && HasOption(back, "render_d3d12", true),
              "Use recommended + Save: the retired switch and the untested renderer go off, a switch the launcher does not know stays");
    }

    // ---- an update adds its new options with their values and leaves the user's own alone
    {
        const std::wstring package = Join(tmp, L"package-options.txt"), user = Join(tmp, L"user-options.txt");
        WriteAll(package, "lua_vm=0\ngfx_view_distance=0\ngfx_render_scale=100\nshaderapi_d3d12=1\nshaderapi_software_occlusion=1\n");
        WriteAll(user, "lua_vm=1\ngfx_view_distance=6\ngfx_aa_method=taa\nshaderapi_software_occlusion=0\n");
        MergeOptions(package, user);
        Check(ReadOptionValue(user, "gfx_view_distance") == "6" && ReadOptionValue(user, "gfx_aa_method") == "taa" && ReadOptionValue(user, "lua_vm") == "1",
              "update: the user's values stay", ReadOptionValue(user, "gfx_view_distance"));
        Check(ReadOptionValue(user, "shaderapi_software_occlusion") == "0", "update: a switch that is off stays off when the release turns it on");
        Check(ReadOptionValue(user, "gfx_render_scale") == "100" && ReadOptionValue(user, "shaderapi_d3d12") == "1",
              "update: a new option keeps the shipped value", ReadOptionValue(user, "gfx_render_scale"));
        // the file of an older release still names a switch that was removed since
        WriteAll(user, "# removed_switch: gone\nremoved_switch=1\nlua_vm=1\n");
        MergeOptions(package, user);
        const auto states = FeatureStates(ReadOptions(user));
        bool vmOn = false;
        for (auto& o : states) if (o.key == "lua_vm") vmOn = o.on;
        WriteOptions(user, SettingsToSave(states));
        Check(vmOn && states.size() == Features().size() && ReadOptionValue(user, "lua_vm") == "1",
              "update: a switch that no longer exists is no trouble", ReadOptionValue(user, "lua_vm"));
    }

    // ---- every switch in the shipped file can be turned off from Settings: it is on the screen,
    // retired, or works only under a switch that is. Saving all off leaves nothing on by itself.
    {
        auto shipped = ReadOptions(L"launcher\\gthruster-options.txt");
        auto offered = [](const std::string& k) { for (auto& f : Features()) if (Offers(f, k)) return true; return false; };
        std::string missing, left, absent;
        for (auto& o : shipped)
        {
            bool ok = offered(o.key);
            for (const char* r : RetiredSwitches()) ok |= o.key == r;
            for (auto& d : DependentSwitches()) ok |= o.key == d.key && offered(d.parent);
            if (!ok) missing += " " + o.key;
        }
        bool defaults = true;
        for (auto& f : Features())
        {
            bool have = false;
            std::vector<const char*> keys{ f.key };
            keys.insert(keys.end(), f.also.begin(), f.also.end());
            for (const char* k : keys)
            {
                have = false;
                for (auto& o : shipped) if (o.key == k) { have = true; defaults &= o.on == f.recommended; }
                if (!have) absent += std::string(" ") + k;
            }
        }
        Check(!shipped.empty() && missing.empty(), "Settings: every shipped switch is offered, retired or depends on an offered one", missing);
        Check(absent.empty() && defaults, "Settings: every offered switch is in the shipped file, with the recommended value", absent);
        // the switches that wait for one of our DLLs are in the file and on, so they work as soon as the user switches that DLL on
        Check(HasOption(shipped, "prop_pass", true) && HasOption(shipped, "translucency_proxies", true) && HasOption(shipped, "fs_lookup_cache", true),
              "Settings: a switch that needs one of our DLLs is shipped on");
        std::wstring f = Join(tmp, L"alloff.txt");
        std::string text; ReadAll(L"launcher\\gthruster-options.txt", text); WriteAll(f, text);
        auto none = FeatureStates(ReadOptions(f));
        for (auto& o : none) o.on = false;
        WriteOptions(f, SettingsToSave(none));
        for (auto& o : ReadOptions(f))
        {
            bool dep = false;
            for (auto& d : DependentSwitches()) dep |= o.key == d.key;
            if (o.on && !dep) left += " " + o.key;
        }
        Check(left.empty(), "Settings: all off and Save leaves no feature on", left);
    }

    // ---- the overlay: on unless launcher.cfg says overlay=0; Save keeps the other settings
    {
        std::wstring f = Join(tmp, L"launcher.cfg");
        WriteAll(f, "# settings\nupdate_repo=owner/name\nupdate_check=1\nshow_window=0\n");
        Check(OverlayEnabled(ReadOptions(f)) && OverlayEnabled({}), "overlay: on when launcher.cfg has no overlay key (or no file)");
        WriteOptions(f, { { "overlay", false } });
        std::string t; ReadAll(f, t);
        Check(!OverlayEnabled(ReadOptions(f)) && t == "# settings\nupdate_repo=owner/name\nupdate_check=1\nshow_window=0\noverlay=0\n",
              "overlay: switched off, the other launcher.cfg lines kept", t);
        WriteOptions(f, { { "overlay", true } });
        ReadAll(f, t);
        Check(OverlayEnabled(ReadOptions(f)) && t.find("overlay=1\n") != std::string::npos && t.find("overlay=0") == std::string::npos, "overlay: switched back on in place", t);
        Check(CompanionCommand(L"C:\\Steam dir\\gthruster64\\gthruster64.exe", 4321, true) == L"\"C:\\Steam dir\\gthruster64\\gthruster64.exe\" companion --pid 4321",
              "overlay: the companion command line", Narrow(CompanionCommand(L"C:\\Steam dir\\gthruster64\\gthruster64.exe", 4321, true)));
        Check(CompanionCommand(L"gthruster64.exe", 4321, false).ends_with(L" companion --pid 4321 --no-overlay"), "overlay off: the companion only writes the session reports");
    }

    // ---- a release with the shared DLLs: --install-to puts g64stream.dll and g64render.dll into gthruster64\bin\win64, the
    // integrity check knows them, and a damaged one comes back from the pristine folder
    {
        std::wstring release = Join(tmp, L"release"), game = Join(tmp, L"installed-game");
        std::vector<std::wstring> files = { L"gthruster64-launcher.exe", L"gthruster64-ingame.dll", L"bin\\win64\\shaderapidx9.dll" };
        for (const std::wstring& dll : SharedDlls()) files.push_back(dll);
        for (auto& f : files) WriteAll(Join(release, f), "content of " + Narrow(f));
        WriteAll(Join(release, L"manifest.txt"), ManifestText(MakeManifest(release, files)));
        WriteAll(Join(release, L"gthruster-options.txt"), "mod_filesystem=0\n");
        std::wstring target = Join(game, L"gthruster64"), why;
        Check(InstallFiles(release, target, why), "install: a release with its manifest installs", Narrow(why));
        bool present = true;
        for (const wchar_t* f : { L"bin\\win64\\g64stream.dll", L"bin\\win64\\g64render.dll", L"gthruster64_core.dll" })
            present &= Exists(Join(target, f)) && Exists(Join(Join(target, L"pristine"), f));
        Check(present, "install: g64stream.dll and g64render.dll land in bin\\win64 (and the core beside the module), each with a pristine copy");
        Check(CheckAndRepair(target).ok == int(files.size()), "install: the integrity check covers every shared DLL");
        WriteAll(Join(target, L"bin\\win64\\g64render.dll"), "changed by Steam's verify");
        DeleteFileW(Join(target, L"bin\\win64\\g64stream.dll").c_str());
        auto repaired = CheckAndRepair(target);
        Check(repaired.repaired.size() == 2 && repaired.broken.empty() && Exists(Join(target, L"bin\\win64\\g64stream.dll")),
              "install: a damaged and a missing shared DLL are restored from pristine");

        // an update that cannot replace one file replaces none; without the obstacle it goes through. The file held open is a
        // pristine copy: those are swapped last, so the shipped files, the two new ones and the manifest all have to go back
        files.push_back(L"tested-builds.txt");
        files.push_back(L"version.txt");
        for (auto& f : files) WriteAll(Join(release, f), "second release's " + Narrow(f));
        WriteAll(Join(release, L"manifest.txt"), ManifestText(MakeManifest(release, files)));
        WriteAll(Join(target, L"gthruster-options.txt"), "mod_filesystem=1\n");
        std::string oldManifest, manifest;
        ReadAll(Join(target, L"manifest.txt"), oldManifest);
        HANDLE held = CreateFileW(Join(Join(target, L"pristine"), L"gthruster64_core.dll").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        const bool refused = held != INVALID_HANDLE_VALUE && !InstallFiles(release, target, why);
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
        ReadAll(Join(target, L"manifest.txt"), manifest);
        const auto untouched = CheckAndRepair(target);
        bool leftovers = false;
        for (auto& f : files)
            for (const std::wstring& at : { Join(target, f), Join(Join(target, L"pristine"), f) }) leftovers |= Exists(at + L".new") || Exists(at + L".old");
        Check(refused && manifest == oldManifest && untouched.ok == int(files.size()) - 2 && untouched.repaired.empty() && untouched.broken.empty() &&
              !Exists(Join(target, L"version.txt")), "update: a file in use makes it fail with the old release intact", Narrow(why));
        Check(!leftovers, "update: a failed one leaves no temporary files");
        const bool updated = InstallFiles(release, target, why);
        Check(updated && CheckAndRepair(target).ok == int(files.size()) && ReadOptionValue(Join(target, L"gthruster-options.txt"), "mod_filesystem") == "1",
              "update: the second release is installed and the user's options stay", updated ? "" : Narrow(why));
        DeleteFileW(Join(target, L"tested-builds.txt").c_str());
        WriteAll(Join(target, L"version.txt"), "damaged");
        Check(CheckAndRepair(target).repaired.size() == 2, "install: tested-builds.txt and version.txt in the manifest are restored too");
        WriteAll(Join(target, L"gthruster64-launcher.exe.old"), "the launcher that ran during the update");
        DeleteReplacedFiles(target);
        Check(!Exists(Join(target, L"gthruster64-launcher.exe.old")), "update: the replaced launcher is deleted at the next start");

        Check(ModuleUsable(target, CheckAndRepair(target)), "start: the module is used when it and its DLLs are intact");
        IntegrityResult damaged;
        damaged.broken = { L"gthruster64_core.dll" };
        Check(!ModuleUsable(target, damaged), "start: a damaged core keeps the module out of the game");

        WriteAll(Join(release, L"bin\\win64\\g64render.dll"), "tampered");
        Check(!InstallFiles(release, Join(game, L"second"), why), "install: a file that does not match the manifest refuses the whole release");
    }

    RemoveTree(tmp);
    printf(g_fail ? "launchertest: FAIL (%d)\n" : "launchertest: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
