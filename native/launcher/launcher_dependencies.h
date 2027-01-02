// gThruster64 launcher: the files of AMD and NVIDIA that FSR, frame generation and DLAA run on. They are not in the release.
// dependencies.txt names each one with its size, its hash, its signer and its address on the maker's own GitHub page; the
// launcher offers the download, and only a file that is exactly the listed one gets into bin\win64. No window and no network
// in here: both come from launcher.cpp, and launchertest.cpp puts local files in the network's place.
#pragma once
#include "launcher_core.h"
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <atomic>
#include <cwctype>
#include <functional>

namespace gtl
{
inline constexpr const wchar_t* kDependencyList = L"dependencies.txt";
inline constexpr const wchar_t* kDependencyFolder = L"bin\\win64";

// ---------------------------------------------------------------- the list

struct Dependency
{
    std::wstring file;                  // in bin\win64
    uint64_t size = 0;
    std::string sha, version;
    std::wstring maker, signer;         // as shown to the user, and the organisation in the file's signature
    std::wstring url, license;
    std::wstring neededBy;              // our DLL in bin\win64 that loads it: a release without that DLL has no use for the file
    std::wstring feature;
    bool nvidiaOnly = false;            // of use, and licensed, only with an NVIDIA card
};

inline bool IsPlainDllName(const std::wstring& name)
{
    return name.size() > 4 && name.find_first_of(L"\\/:*?\"<>|") == std::wstring::npos && _wcsicmp(name.c_str() + name.size() - 4, L".dll") == 0;
}
// An https address and nothing else: one goes to the network, one to the user's browser.
inline bool IsHttpsAddress(const std::wstring& url)
{
    const std::wstring scheme = L"https://";
    if (url.size() <= scheme.size() || url.compare(0, scheme.size(), scheme) != 0) return false;
    for (wchar_t c : url) if (c <= L' ' || c == L'"' || c == L'\\' || c >= 127) return false;
    return true;
}

// One "key value" line of an entry; false when the entry cannot be used because of it.
inline bool ReadDependencyField(Dependency& d, const std::string& key, const std::string& value)
{
    constexpr uint64_t largest = 256ull << 20;      // several times the largest of today's files
    const std::wstring text = Widen(value);
    if (value.empty()) return false;
    if (key == "size")
    {
        if (value.size() > 12 || value.find_first_not_of("0123456789") != std::string::npos) return false;
        d.size = _strtoui64(value.c_str(), nullptr, 10);
        return d.size > 0 && d.size <= largest;
    }
    if (key == "sha256") { d.sha = value; return value.size() == 64 && value.find_first_not_of("0123456789abcdef") == std::string::npos; }
    if (key == "version") { d.version = value; return true; }
    if (key == "maker") { d.maker = text; return true; }
    if (key == "signer") { d.signer = text; return true; }
    if (key == "url") { d.url = text; return IsHttpsAddress(text); }
    if (key == "license") { d.license = text; return IsHttpsAddress(text); }
    if (key == "needed-by") { d.neededBy = text; return IsPlainDllName(text); }
    if (key == "feature") { d.feature = text; return true; }
    if (key == "gpu") { d.nvidiaOnly = value == "nvidia"; return d.nvidiaOnly; }
    return false;
}
// dependencies.txt: an entry starts at its "file <name>" line, the lines below it are its fields. An entry with a line that
// cannot be read, a missing field or the name of an earlier one is left out.
inline std::vector<Dependency> ReadDependencies(const std::wstring& listFile)
{
    std::vector<Dependency> out;
    std::string text;
    if (!ReadAll(listFile, text)) return out;
    Dependency entry;
    bool readable = false;
    auto closeEntry = [&]
    {
        bool complete = readable && entry.size && !entry.sha.empty() && !entry.version.empty() && !entry.maker.empty() && !entry.signer.empty() &&
                        !entry.url.empty() && !entry.license.empty() && !entry.neededBy.empty() && !entry.feature.empty();
        for (auto& d : out) complete &= _wcsicmp(d.file.c_str(), entry.file.c_str()) != 0;
        if (complete) out.push_back(entry);
    };
    for (auto& l : Lines(text))
    {
        if (l[0] == '#') continue;
        const size_t space = l.find(' ');
        const std::string key = l.substr(0, space), value = space == std::string::npos ? std::string() : l.substr(space + 1);
        if (key == "file")
        {
            closeEntry();
            entry = {};
            entry.file = Widen(value);
            readable = IsPlainDllName(entry.file);
        }
        else readable = readable && ReadDependencyField(entry, key, value);
    }
    closeEntry();
    return out;
}
// Names this list in launcher.cfg once the user has declined its files: another list is another question.
inline std::string DependencyListId(const std::wstring& root) { return Sha256File(Join(root, kDependencyList)).substr(0, 16); }

// ---------------------------------------------------------------- what is installed

inline std::wstring DependencyPath(const std::wstring& root, const Dependency& d) { return Join(Join(root, kDependencyFolder), d.file); }

enum class DependencyState { Ready, Missing, Different };
struct DependencyStatus { Dependency file; DependencyState state = DependencyState::Missing; };

inline std::vector<DependencyStatus> CheckDependencies(const std::wstring& root, const std::vector<Dependency>& list, BuildHashes& hashes)
{
    std::vector<DependencyStatus> out;
    for (auto& d : list)
    {
        DependencyState state = DependencyState::Missing;
        if (Exists(DependencyPath(root, d)))
            state = hashes.Hash(root, Join(kDependencyFolder, d.file)) == d.sha ? DependencyState::Ready : DependencyState::Different;
        out.push_back({ d, state });
    }
    hashes.Save();
    return out;
}

// A file other than the listed one must not be loaded: it is renamed to <file>.unlisted, which nothing looks for. False when
// one could not be renamed.
inline bool SetAsideUnlistedFiles(const std::wstring& root, const std::vector<DependencyStatus>& files)
{
    bool all = true;
    for (auto& f : files)
    {
        const std::wstring path = DependencyPath(root, f.file);
        if (f.state == DependencyState::Different) all &= MoveFileExW(path.c_str(), (path + L".unlisted").c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    }
    return all;
}

// Puts a file that lies in one of `folders` into place where the installed one is missing or another. The names of those placed.
inline std::vector<std::wstring> PlaceLocalDependencies(const std::wstring& root, const std::vector<Dependency>& list, const std::vector<std::wstring>& folders)
{
    std::vector<std::wstring> placed;
    for (auto& d : list)
    {
        const std::wstring path = DependencyPath(root, d), copy = path + L".download";
        if (Sha256File(path) == d.sha) continue;
        for (auto& folder : folders)
        {
            const std::wstring from = Join(folder, d.file);
            if (Sha256File(from) != d.sha) continue;
            if (CopyOver(from, copy) && Sha256File(copy) == d.sha && MoveFileExW(copy.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                placed.push_back(d.file);
                break;
            }
            DeleteFileW(copy.c_str());
        }
    }
    return placed;
}

// Installs a release as InstallFiles does, and takes the makers' files from the package, from an older release's pristine
// copies or from `folders` where they are there, so that they need no download. A file that is in place already stays.
inline bool InstallRelease(const std::wstring& package, const std::wstring& target, std::vector<std::wstring> folders, std::wstring& why)
{
    if (!InstallFiles(package, target, why)) return false;
    folders.push_back(Join(package, kDependencyFolder));
    folders.push_back(Join(Join(target, L"pristine"), kDependencyFolder));
    PlaceLocalDependencies(target, ReadDependencies(Join(target, kDependencyList)), folders);
    return true;
}

// Deletes what is no longer needed beside the files: a download that was cut off, and, once the listed file is in place, the
// file it replaced and the pristine copy of a release that still shipped it.
inline void DeleteDependencyLeftovers(const std::wstring& root, const std::vector<DependencyStatus>& files)
{
    const auto shipped = ReadManifest(Join(root, L"manifest.txt"));
    for (auto& f : files)
    {
        const std::wstring path = DependencyPath(root, f.file), relative = Join(kDependencyFolder, f.file.file);
        DeleteFileW((path + L".download").c_str());
        if (f.state != DependencyState::Ready) continue;
        DeleteFileW((path + L".unlisted").c_str());
        bool listed = shipped.empty();
        for (auto& e : shipped) listed |= _wcsicmp(e.path.c_str(), relative.c_str()) == 0;
        if (!listed) DeleteFileW(Join(Join(root, L"pristine"), relative).c_str());
    }
}

// ---------------------------------------------------------------- the question

// The files that this release can use on this computer.
inline std::vector<DependencyStatus> UsableDependencies(const std::wstring& root, const std::vector<DependencyStatus>& files, bool nvidiaCard)
{
    std::vector<DependencyStatus> out;
    for (auto& f : files)
        if (Exists(Join(Join(root, kDependencyFolder), f.file.neededBy)) && (nvidiaCard || !f.file.nvidiaOnly)) out.push_back(f);
    return out;
}
inline std::vector<Dependency> DependenciesToOffer(const std::vector<DependencyStatus>& usable)
{
    std::vector<Dependency> out;
    for (auto& f : usable) if (f.state != DependencyState::Ready) out.push_back(f.file);
    return out;
}
// Whether the window asks by itself: not while DirectX 12 is off, since only that mode uses the files. Settings offers them in any case.
inline bool ShouldAskForDependencies(const std::vector<Dependency>& offers, const std::string& listId, const std::string& declinedId, bool online, bool directX12)
{
    return !offers.empty() && online && directX12 && listId != declinedId;
}
// Nothing is downloaded without a yes.
inline std::vector<Dependency> DependenciesToDownload(const std::vector<Dependency>& offers, UserAnswer answer)
{
    return answer == UserAnswer::Yes ? offers : std::vector<Dependency>();
}

inline uint64_t TotalSize(const std::vector<Dependency>& files)
{
    uint64_t total = 0;
    for (auto& d : files) total += d.size;
    return total;
}
inline std::wstring Megabytes(uint64_t bytes)
{
    wchar_t text[32];
    swprintf_s(text, L"%.1f MB", double(bytes) / 1e6);
    return text;
}
// "FSR, frame generation and DLAA": each text once, in the list's order.
inline std::wstring NamesOf(const std::vector<Dependency>& files, std::wstring Dependency::* field)
{
    std::vector<std::wstring> names;
    for (auto& d : files)
    {
        bool have = false;
        for (auto& n : names) have |= n == d.*field;
        if (!have) names.push_back(d.*field);
    }
    std::wstring text;
    for (size_t i = 0; i < names.size(); i++) text += (i == 0 ? L"" : i + 1 == names.size() ? L" and " : L", ") + names[i];
    return text;
}
inline std::wstring DependencyQuestion(const std::vector<Dependency>& offers)
{
    std::wstring features = NamesOf(offers, &Dependency::feature);
    const bool several = features.find(L" and ") != std::wstring::npos;
    if (!features.empty()) features[0] = wchar_t(towupper(features[0]));
    return features + (several ? L" need " : L" needs ") + (offers.size() == 1 ? L"a file from " : L"files from ") +
           NamesOf(offers, &Dependency::maker) + (offers.size() == 1 ? L". Download it now?" : L". Download them now?");
}
// The line beside the button on the Settings screen.
inline std::wstring DependencySummary(const std::vector<DependencyStatus>& usable)
{
    const auto offers = DependenciesToOffer(usable);
    if (!offers.empty()) return L"for " + NamesOf(offers, &Dependency::feature) + L": " + Megabytes(TotalSize(offers)) + L" to download";
    std::vector<Dependency> all;
    for (auto& f : usable) all.push_back(f.file);
    return L"for " + NamesOf(all, &Dependency::feature) + L": in place";
}

// ---------------------------------------------------------------- the download

// Takes the next bytes; false stops the transfer.
using ByteSink = std::function<bool(const void* bytes, size_t count)>;
// Passes what is at an address to the sink. False with the reason when it did not get to the end.
using FetchAddress = std::function<bool(const std::wstring& url, const ByteSink& sink, std::wstring& why)>;
// Whether a file, open for reading as `open`, has a valid signature of this organisation.
using CheckSignature = std::function<bool(const std::wstring& file, HANDLE open, const std::wstring& organisation, std::wstring& why)>;

// Streams an address to a file of at most `limit` bytes. The file is deleted when that fails.
inline bool DownloadToFile(const std::wstring& url, const std::wstring& file, uint64_t limit, const FetchAddress& fetch, std::wstring& why)
{
    MakeDirs(DirOf(file));
    HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { why = L"could not write " + file; return false; }
    uint64_t written = 0;
    std::wstring writeError;
    bool ok = fetch(url, [&](const void* bytes, size_t count)
    {
        if (count > limit - written) { writeError = L"it is larger than it should be"; return false; }
        DWORD put = 0;
        if (!WriteFile(h, bytes, DWORD(count), &put, nullptr) || put != count)
        {
            writeError = GetLastError() == ERROR_DISK_FULL ? L"the disk is full" : L"could not write " + file;
            return false;
        }
        written += count;
        return true;
    }, why);
    CloseHandle(h);
    if (!writeError.empty()) { why = writeError; ok = false; }
    if (!ok) DeleteFileW(file.c_str());
    return ok;
}

// One run of the downloads the user agreed to. The worker thread writes, the window reads; `placed` and `why` are the
// worker's until `finished` is set.
struct DownloadRun
{
    std::vector<Dependency> files;
    std::atomic<bool> cancel{ false }, finished{ false };
    std::atomic<size_t> current{ 0 };       // index into `files`
    std::atomic<uint64_t> received{ 0 };    // bytes of all files so far
    std::vector<std::wstring> placed;
    std::wstring why;                       // why it ended early; empty when every file is in place
};

// Renames an open file over another one. The handle needs the DELETE access right.
inline bool RenameOpenFile(HANDLE file, const std::wstring& to)
{
    const size_t nameBytes = to.size() * sizeof(wchar_t);
    std::vector<uint8_t> buffer(sizeof(FILE_RENAME_INFO) + nameBytes);      // the struct holds the closing zero
    auto* const rename = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    rename->ReplaceIfExists = TRUE;
    rename->FileNameLength = DWORD(nameBytes);
    memcpy(rename->FileName, to.data(), nameBytes);
    return SetFileInformationByHandle(file, FileRenameInfo, rename, DWORD(buffer.size())) != 0;
}

// Downloads one file to <file>.download beside its target, and renames it into place when size, hash and signature are right.
inline bool DownloadDependency(const std::wstring& root, const Dependency& d, DownloadRun& run, const FetchAddress& fetch, const CheckSignature& signedBy, std::wstring& why)
{
    const std::wstring path = DependencyPath(root, d), part = path + L".download";
    const FetchAddress counted = [&](const std::wstring& url, const ByteSink& sink, std::wstring& reason)
    {
        return fetch(url, [&](const void* bytes, size_t count)
        {
            if (run.cancel || !sink(bytes, count)) return false;
            run.received += count;
            return true;
        }, reason);
    };
    const bool complete = DownloadToFile(d.url, part, d.size, counted, why);
    if (run.cancel) why = L"it was cancelled";
    if (!complete) return false;

    // One handle from the checks to the rename, which lets nobody write, rename or delete the file: what gets into place is
    // what was checked.
    HANDLE held = CreateFileW(part.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    uint64_t size = 0;
    bool ok = false;
    if (held == INVALID_HANDLE_VALUE) why = L"the downloaded file cannot be read";
    else if (Sha256File(part, &size) != d.sha || size != d.size) why = L"it is not the file this release was made with";
    else if (!signedBy(part, held, d.signer, why)) { if (why.empty()) why = L"its signature is not right"; }
    else if (run.cancel) why = L"it was cancelled";
    else if (!RenameOpenFile(held, path)) why = L"could not put it in place (close Garry's Mod, then try again)";
    else ok = true;
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    if (!ok) DeleteFileW(part.c_str());
    return ok;
}

// On the worker thread: the files one after the other, up to the first that fails.
inline void RunDownload(const std::wstring& root, DownloadRun& run, const FetchAddress& fetch, const CheckSignature& signedBy)
{
    for (size_t i = 0; i < run.files.size(); i++)
    {
        const Dependency& d = run.files[i];
        run.current = i;
        std::wstring why;
        if (run.cancel) why = L"it was cancelled";
        else if (DownloadDependency(root, d, run, fetch, signedBy, why)) { run.placed.push_back(d.file); continue; }
        run.why = d.file + L": " + why;
        break;
    }
    run.finished.store(true, std::memory_order_release);
}

// Windows' own check of the signature, and the organisation in the signer's certificate. Without the revocation check, which
// can wait for a server; the hash has already said that the file is the listed one. `open` may be null: the file is then opened
// here. Needs wintrust.lib and crypt32.lib.
inline bool HasSignatureOf(const std::wstring& file, HANDLE open, const std::wstring& organisation, std::wstring& why)
{
    WINTRUST_FILE_INFO info{ sizeof info };
    info.pcwszFilePath = file.c_str();
    info.hFile = open;
    WINTRUST_DATA trust{ sizeof trust };
    trust.dwUIChoice = WTD_UI_NONE;
    trust.fdwRevocationChecks = WTD_REVOKE_NONE;
    trust.dwUnionChoice = WTD_CHOICE_FILE;
    trust.pFile = &info;
    trust.dwStateAction = WTD_STATEACTION_VERIFY;
    trust.dwProvFlags = WTD_REVOCATION_CHECK_NONE;
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const HWND noWindow = HWND(INVALID_HANDLE_VALUE);
    const LONG result = WinVerifyTrust(noWindow, &action, &trust);
    std::wstring signer;
    if (result == ERROR_SUCCESS)
    {
        CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
        CRYPT_PROVIDER_SGNR* chain = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        if (chain && chain->csCertChain)
        {
            char organisationName[] = szOID_ORGANIZATION_NAME;
            wchar_t name[256] = L"";
            CertGetNameStringW(chain->pasCertChain[0].pCert, CERT_NAME_ATTR_TYPE, 0, organisationName, name, 256);
            signer = name;
        }
    }
    trust.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(noWindow, &action, &trust);
    if (result != ERROR_SUCCESS) why = L"it has no valid signature";
    else if (signer != organisation) why = L"it is signed by " + (signer.empty() ? std::wstring(L"someone unknown") : signer) + L", not by " + organisation;
    return result == ERROR_SUCCESS && signer == organisation;
}
}  // namespace gtl
