// Offline tests of the launcher's logic (launcher_core.h): integrity repair, the game build
// check, Steam launch option edits, the start command and the update consent rule, and of the files of
// AMD and NVIDIA (launcher_dependencies.h). Everything happens in a temporary folder; Steam's own files and
// the game are not touched, and nothing uses the network.
#include "launcher_dependencies.h"
#include <shellapi.h>
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "wintrust.lib")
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

// An entry of dependencies.txt for a file with this content.
static std::string DependencyEntry(const std::wstring& tmp, const std::string& name, const std::string& content, const std::string& neededBy, const std::string& more = "")
{
    const std::wstring file = Join(tmp, L"entry.bin");
    WriteAll(file, content);
    return "file " + name + "\nsize " + std::to_string(content.size()) + "\nsha256 " + Sha256File(file) + "\nversion 1.2\nsigner Maker Corporation\nmaker Maker\n" +
           "url https://files.example/" + name + "\nlicense https://files.example/license\nneeded-by " + neededBy + "\nfeature FSR\n" + more;
}
static size_t CountDependencies(const std::wstring& tmp, const std::string& text)
{
    WriteAll(Join(tmp, L"list.txt"), text);
    return ReadDependencies(Join(tmp, L"list.txt")).size();
}
static std::string With(std::string text, const std::string& from, const std::string& to)
{
    return text.replace(text.find(from), from.size(), to);
}

// The list, and which files the launcher asks about.
static void TestDependencyList(const std::wstring& tmp)
{
    const std::string good = DependencyEntry(tmp, "maker_a.dll", "content a", "g64fsr.dll"), other = DependencyEntry(tmp, "maker_b.dll", "content b", "g64dlaa.dll", "gpu nvidia\n");
    Check(CountDependencies(tmp, "# comment\n" + good + "\r\n" + other) == 2, "files list: every complete entry is read");
    bool refused = true;
    for (const char* name : { "..\\outside.dll", "sub\\maker_a.dll", "sub/maker_a.dll", "C:maker_a.dll", "maker_a.exe", ".dll" })
        refused &= CountDependencies(tmp, With(good, "file maker_a.dll", std::string("file ") + name) + other) == 1;
    Check(refused, "files list: a name that leaves bin\\win64 or is not a DLL's is left out");
    Check(CountDependencies(tmp, With(good, "url https://", "url http://") + other) == 1 && CountDependencies(tmp, With(good, "license https://", "license file://") + other) == 1,
          "files list: an address that is not https is left out");
    bool malformed = true;
    for (const auto& [from, to] : std::vector<std::pair<std::string, std::string>>{ { "size 9", "size 9x" }, { "size 9", "size 0" }, { "size 9", "size 99999999999" }, { "size 9\n", "" },
                                                                                      { "sha256 ", "sha256 zz" }, { "version 1.2", "version" }, { "maker Maker", "unknown Maker" } })
        malformed &= CountDependencies(tmp, With(good, from, to) + other) == 1;
    Check(malformed && CountDependencies(tmp, good + good) == 1 && CountDependencies(tmp, "size 5\n" + good) == 1, "files list: a malformed, incomplete or repeated entry is left out, the others stay");

    const auto shipped = ReadDependencies(L"launcher\\dependencies.txt");
    bool vendors = shipped.size() == 4;
    for (auto& d : shipped)
        vendors &= d.maker == L"AMD" ? d.signer == L"Advanced Micro Devices" && d.url.starts_with(L"https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/")
                                     : d.signer == L"NVIDIA Corporation" && d.url.starts_with(L"https://raw.githubusercontent.com/NVIDIA/DLSS/") && d.nvidiaOnly;
    Check(vendors, "files list: the shipped list is complete and names the makers' own repositories", std::to_string(shipped.size()));
    Check(DependencyQuestion(shipped) == L"FSR, frame generation and DLAA need files from AMD and NVIDIA. Download them now?" && !shipped.empty() &&
          DependencyQuestion({ shipped.back() }) == L"DLAA needs a file from NVIDIA. Download it now?", "files: the question names features and makers", Narrow(DependencyQuestion(shipped)));

    // which files are missing or wrong, and which of them are of use here
    const std::wstring root = Join(tmp, L"files-state");
    WriteAll(Join(tmp, L"list.txt"), good + other + DependencyEntry(tmp, "maker_c.dll", "content c", "g64fsr.dll"));
    const auto list = ReadDependencies(Join(tmp, L"list.txt"));
    WriteAll(Join(root, L"bin\\win64\\maker_a.dll"), "content a");
    WriteAll(Join(root, L"bin\\win64\\maker_c.dll"), "another version");
    BuildHashes hashes(Join(tmp, L"files-cache.txt"));
    const auto files = CheckDependencies(root, list, hashes);
    Check(files.size() == 3 && files[0].state == DependencyState::Ready && files[1].state == DependencyState::Missing && files[2].state == DependencyState::Different,
          "files: the right one, a missing one and another version are told apart");
    WriteAll(Join(root, L"bin\\win64\\g64fsr.dll"), "ours");
    const auto withoutDlaa = DependenciesToOffer(UsableDependencies(root, files, true));
    WriteAll(Join(root, L"bin\\win64\\g64dlaa.dll"), "ours");
    const auto onOtherCard = DependenciesToOffer(UsableDependencies(root, files, false)), onNvidia = DependenciesToOffer(UsableDependencies(root, files, true));
    Check(withoutDlaa.size() == 1 && withoutDlaa[0].file == L"maker_c.dll" && onOtherCard.size() == 1 && onNvidia.size() == 2,
          "files: offered only when a DLL of ours needs them, NVIDIA's only with an NVIDIA card, and never one that is right");

    Check(ShouldAskForDependencies(onNvidia, "list2", "list1", true, true) && ShouldAskForDependencies(onNvidia, "list1", "", true, true), "files: the window asks, and again when the list has changed");
    Check(!ShouldAskForDependencies(onNvidia, "list1", "list1", true, true) && !ShouldAskForDependencies(onNvidia, "list1", "", false, true) && !ShouldAskForDependencies(onNvidia, "list1", "", true, false) && !ShouldAskForDependencies({}, "list1", "", true, true),
          "files: no question after Not now, without a network or with everything in place");
    Check(DependenciesToDownload(onNvidia, UserAnswer::None).empty() && DependenciesToDownload(onNvidia, UserAnswer::No).empty() &&
          DependenciesToDownload(onNvidia, UserAnswer::Yes).size() == 2, "files: nothing is downloaded without a yes");

    Check(SetAsideUnlistedFiles(root, files) && !Exists(Join(root, L"bin\\win64\\maker_c.dll")) && Exists(Join(root, L"bin\\win64\\maker_c.dll.unlisted")) &&
          Exists(Join(root, L"bin\\win64\\maker_a.dll")), "files: another version is renamed, so that the game cannot load it");
}

// The download, with a local file in the network's place.
static void TestDependencyDownload(const std::wstring& tmp)
{
    const std::wstring root = Join(tmp, L"files-download"), target = Join(root, L"bin\\win64\\maker_a.dll"), served = Join(tmp, L"served.bin");
    const std::string content(300000, 'a');
    WriteAll(Join(tmp, L"list.txt"), DependencyEntry(tmp, "maker_a.dll", content, "g64fsr.dll"));
    const auto list = ReadDependencies(Join(tmp, L"list.txt"));
    int fetched = 0;
    const FetchAddress fetch = [&](const std::wstring& url, const ByteSink& sink, std::wstring& why)
    {
        fetched++;
        std::string bytes;
        if (url != L"https://files.example/maker_a.dll" || !ReadAll(served, bytes)) { why = L"no connection"; return false; }
        constexpr size_t chunk = 65536;
        for (size_t at = 0; at < bytes.size(); at += chunk) if (!sink(bytes.data() + at, min(chunk, bytes.size() - at))) return false;
        return true;
    };
    const CheckSignature rightSigner = [](const std::wstring&, HANDLE, const std::wstring& organisation, std::wstring&) { return organisation == L"Maker Corporation"; };
    const CheckSignature wrongSigner = [](const std::wstring&, HANDLE, const std::wstring&, std::wstring& why) { why = L"it is signed by Someone Else"; return false; };
    const auto download = [&](const std::vector<Dependency>& files, const CheckSignature& signature, DownloadRun& run) { run.files = files; RunDownload(root, run, fetch, signature); };
    const auto nothingLeft = [&] { return !Exists(target) && !Exists(target + L".download"); };

    WriteAll(served, content);
    {
        DownloadRun run;
        download(DependenciesToDownload(list, UserAnswer::No), rightSigner, run);
        Check(run.finished && fetched == 0 && nothingLeft(), "download: without a yes no address is read");
    }
    {
        DownloadRun run;
        download(list, wrongSigner, run);
        Check(run.placed.empty() && run.why.find(L"signed by Someone Else") != std::wstring::npos && nothingLeft(), "download: a file with another signer is refused and deleted", Narrow(run.why));
    }
    {
        DownloadRun run;
        WriteAll(served, content.substr(0, content.size() - 1) + "b");
        download(list, rightSigner, run);
        Check(run.placed.empty() && !run.why.empty() && nothingLeft(), "download: a damaged file is refused and deleted", Narrow(run.why));
    }
    {
        DownloadRun shorter, longer;
        WriteAll(served, content.substr(1));
        download(list, rightSigner, shorter);
        WriteAll(served, content + "more");
        download(list, rightSigner, longer);
        Check(shorter.placed.empty() && longer.placed.empty() && longer.why.find(L"larger") != std::wstring::npos && longer.received <= content.size() && nothingLeft(),
              "download: a file that is too short or too long is refused and deleted", Narrow(longer.why));
    }
    {
        DownloadRun run;
        DeleteFileW(served.c_str());
        download(list, rightSigner, run);
        Check(run.placed.empty() && run.why.find(L"no connection") != std::wstring::npos && nothingLeft(), "download: a failed connection is reported");
    }
    WriteAll(served, content);
    {
        DownloadRun run;
        run.files = list;
        const FetchAddress cancelledHalfWay = [&](const std::wstring& url, const ByteSink& sink, std::wstring& why)
        {
            return fetch(url, [&](const void* bytes, size_t count) { const bool more = sink(bytes, count); run.cancel = true; return more; }, why);
        };
        RunDownload(root, run, cancelledHalfWay, rightSigner);
        Check(run.finished && run.placed.empty() && run.received > 0 && run.received < content.size() && nothingLeft(), "download: cancelled half way, nothing stays");
    }
    {
        DownloadRun run;
        download(list, rightSigner, run);
        Check(run.why.empty() && run.placed.size() == 1 && run.received == content.size() && Sha256File(target) == list[0].sha && !Exists(target + L".download"),
              "download: the right file is put in place", Narrow(run.why));
    }

    {
        // the file is replaced while its signature is checked, the last step before the rename
        DownloadRun run;
        bool replaced = false;
        const std::wstring other = Join(tmp, L"other.bin");
        WriteAll(other, "another file");
        DeleteFileW(target.c_str());
        const CheckSignature replacing = [&](const std::wstring& file, HANDLE, const std::wstring&, std::wstring&)
        {
            replaced = MoveFileExW(other.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING) || MoveFileExW(file.c_str(), (file + L".moved").c_str(), 0) ||
                       DeleteFileW(file.c_str()) || CopyOver(other, file);
            return true;
        };
        download(list, replacing, run);
        Check(!replaced && run.placed.size() == 1 && Sha256File(target) == list[0].sha, "download: nobody can replace the file between its checks and the rename", Narrow(run.why));
    }

    // Windows' own signature check: no signature, a file of Windows, and the makers' files where their SDKs are
    std::wstring why;
    const bool unsignedRefused = !HasSignatureOf(target, nullptr, L"Maker Corporation", why);
    Check(unsignedRefused && !why.empty(), "signature: a file without one is refused", Narrow(why));
    wchar_t windows[MAX_PATH];
    GetWindowsDirectoryW(windows, MAX_PATH);
    const std::wstring explorer = Join(windows, L"explorer.exe");
    Check(HasSignatureOf(explorer, nullptr, L"Microsoft Corporation", why), "signature: the signer's organisation is read");
    const bool otherRefused = !HasSignatureOf(explorer, nullptr, L"NVIDIA Corporation", why);
    Check(otherRefused && why.find(L"Microsoft Corporation") != std::wstring::npos, "signature: another organisation's file is refused", Narrow(why));
    {
        // with the handle the download holds, which shares the file for reading only
        const std::wstring copy = Join(tmp, L"signed.exe");
        CopyOver(explorer, copy);
        HANDLE held = CreateFileW(copy.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        Check(held != INVALID_HANDLE_VALUE && HasSignatureOf(copy, held, L"Microsoft Corporation", why), "signature: read through the handle of a download", Narrow(why));
        if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    }
    for (auto& d : ReadDependencies(L"launcher\\dependencies.txt"))
        for (const wchar_t* sdk : { L"..\\third_party\\amd-fsr\\signedbin", L"..\\third_party\\nvidia-dlss\\lib\\Windows_x86_64\\rel" })
            if (const std::wstring file = Join(sdk, d.file); Exists(file))
                Check(Sha256File(file) == d.sha && HasSignatureOf(file, nullptr, d.signer, why), "signature: the maker's file is the listed one and signed by the maker", Narrow(d.file));
}

// The makers' files through an install, an update and the integrity check.
static void TestDependencyInstall(const std::wstring& tmp)
{
    const std::wstring release = Join(tmp, L"files-release"), target = Join(tmp, L"files-game\\gthruster64"), bin = L"bin\\win64", sdk = Join(tmp, L"sdk");
    const std::vector<std::wstring> shipped = { L"gthruster64-ingame.dll", L"bin\\win64\\g64fsr.dll", kDependencyList };
    const auto package = [&](const std::string& list)
    {
        for (auto& f : shipped) WriteAll(Join(release, f), "content of " + Narrow(f));
        WriteAll(Join(release, kDependencyList), list);
        WriteAll(Join(release, L"manifest.txt"), ManifestText(MakeManifest(release, shipped)));
    };
    const std::string first = DependencyEntry(tmp, "maker_a.dll", "content a", "g64fsr.dll") + DependencyEntry(tmp, "maker_b.dll", "content b", "g64fsr.dll");
    package(first);
    std::wstring why;
    const bool installed = InstallRelease(release, target, {}, why);
    const auto without = CheckAndRepair(target);
    Check(installed && without.ok == int(shipped.size()) && without.broken.empty() && !Exists(Join(Join(target, bin), L"maker_a.dll")),
          "install: a release without the makers' files is complete, and missing ones are no damage", Narrow(why));
    WriteAll(Join(sdk, L"maker_a.dll"), "content a");
    WriteAll(Join(sdk, L"maker_b.dll"), "not the listed file");
    const bool fromFolder = InstallRelease(release, target, { sdk }, why);
    Check(fromFolder && Exists(Join(Join(target, bin), L"maker_a.dll")) && !Exists(Join(Join(target, bin), L"maker_b.dll")), "install: the right file in a named folder is used, another is not");
    WriteAll(Join(Join(release, bin), L"maker_b.dll"), "content b");
    const bool beside = InstallRelease(release, target, {}, why);
    const auto with = CheckAndRepair(target);
    Check(beside && Exists(Join(Join(target, bin), L"maker_b.dll")) && with.ok == int(shipped.size()) && with.broken.empty() && with.repaired.empty(),
          "install: files beside the package are used, and the integrity check passes with them");

    // an update keeps them; the one its list names in another version is found
    DeleteFileW(Join(Join(release, bin), L"maker_b.dll").c_str());
    package(DependencyEntry(tmp, "maker_a.dll", "content a", "g64fsr.dll") + DependencyEntry(tmp, "maker_b.dll", "newer content b", "g64fsr.dll"));
    const std::string idBefore = DependencyListId(target);
    const bool updated = InstallRelease(release, target, {}, why);
    BuildHashes hashes(Join(tmp, L"install-cache.txt"));
    const auto list = ReadDependencies(Join(target, kDependencyList));
    auto files = CheckDependencies(target, list, hashes);
    Check(updated && files.size() == 2 && files[0].state == DependencyState::Ready && files[1].state == DependencyState::Different && DependencyListId(target) != idBefore,
          "update: a good file stays in place, and a new version in the list is offered");

    // what an older release left: its pristine copies of the files, and a download that was cut off
    const std::wstring pristineA = Join(Join(Join(target, L"pristine"), bin), L"maker_a.dll"), installedA = Join(Join(target, bin), L"maker_a.dll");
    WriteAll(pristineA, "content a");
    DeleteFileW(installedA.c_str());
    WriteAll(installedA + L".download", "part");
    const auto placed = PlaceLocalDependencies(target, list, { DirOf(pristineA) });
    files = CheckDependencies(target, list, hashes);
    DeleteDependencyLeftovers(target, files);
    Check(placed.size() == 1 && files[0].state == DependencyState::Ready && !Exists(pristineA) && !Exists(installedA + L".download"),
          "files: taken from an older release's pristine copy, and the leftovers are deleted");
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

    TestDependencyList(tmp);
    TestDependencyDownload(tmp);
    TestDependencyInstall(tmp);

    RemoveTree(tmp);
    printf(g_fail ? "launchertest: FAIL (%d)\n" : "launchertest: PASS\n", g_fail);
    return g_fail ? 1 : 0;
}
