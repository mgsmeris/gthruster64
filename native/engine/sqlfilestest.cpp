// Offline test of engine/sqlfiles.h on the SQLite of the installed client.dll: sqlfilestest.exe
//
// Everything runs on databases of its own in a new folder below the temp folder. The same statements run with the shipped file
// layer and with the changed one and have to give the same rows and files. A journal left by a program that died in the middle of
// a write has to be found and rolled back, also when it appears while the database is open.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

#include "sqlfiles.h"

namespace
{
namespace fs = std::filesystem;
constexpr size_t RvaOpen = 0x50A7A0, RvaClose = 0x508A70, RvaExec = 0x509690;

int g_fail;
void Check(bool ok, const char* what)
{
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) g_fail++;
}

unsigned char* g_dll;

class Database
{
public:
    explicit Database(const fs::path& path)
    {
        reinterpret_cast<int (*)(const char*, void**)>(g_dll + RvaOpen)(path.string().c_str(), &handle_);
        Run("PRAGMA synchronous = OFF; PRAGMA read_uncommitted = 1; PRAGMA temp_store = MEMORY;");   // as the game
    }
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    ~Database() { reinterpret_cast<int (*)(void*)>(g_dll + RvaClose)(handle_); }

    // The result code and all rows as text.
    std::string Run(const char* sql)
    {
        std::string rows;
        const auto row = [](void* to, int count, char** values, char**) {
            for (int i = 0; i < count; i++) static_cast<std::string*>(to)->append(values[i] ? values[i] : "NULL").append("|");
            return 0;
        };
        using Row = int (*)(void*, int, char**, char**);
        const int code = reinterpret_cast<int (*)(void*, const char*, Row, void*, char**)>(g_dll + RvaExec)(handle_, sql, row, &rows, nullptr);
        return std::to_string(code) + ":" + rows;
    }

private:
    void* handle_ = nullptr;
};

std::string Contents(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return { std::istreambuf_iterator<char>(file), {} };
}

void Overwrite(const fs::path& path, const std::string& bytes)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    DWORD written = 0;
    WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    SetEndOfFile(file);
    CloseHandle(file);
}

fs::path JournalOf(fs::path database) { return database += "-journal"; }

constexpr const char* Fill = "CREATE TABLE t(k INTEGER PRIMARY KEY, v TEXT);"
                             "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 2000) INSERT INTO t SELECT i, 'value ' || i FROM n;";
constexpr const char* Sum = "SELECT count(*), sum(length(v)), min(v), max(v) FROM t";

std::vector<std::string> Session(const fs::path& path)
{
    std::vector<std::string> results;
    Database database(path);
    results.push_back(database.Run(Fill));
    results.push_back(database.Run(Sum));
    results.push_back(database.Run("UPDATE t SET v = 'changed' WHERE k % 7 = 0"));
    results.push_back(database.Run("BEGIN; DELETE FROM t WHERE k < 100; ROLLBACK;"));
    results.push_back(database.Run("INSERT INTO t VALUES(1, 'twice')"));   // an error
    results.push_back(database.Run("SELECT * FROM missing"));              // an error
    results.push_back(database.Run(Sum));
    results.push_back(std::to_string(fs::exists(JournalOf(path))));
    return results;
}

struct Interrupted
{
    std::string database, journal;
};

// The two files as a program leaves them that dies in the middle of a write: part of the change is in the database already.
Interrupted InterruptWrite(const fs::path& path)
{
    Database database(path);
    database.Run(Fill);
    database.Run("PRAGMA cache_size = 2; BEGIN; UPDATE t SET v = 'half written, longer than before';");
    const Interrupted files = { Contents(path), Contents(JournalOf(path)) };
    database.Run("ROLLBACK");
    return files;
}

void TestAttributes(const fs::path& folder)
{
    puts("the answers");
    const fs::path file = folder / "there.db", subfolder = folder / "folder";
    Overwrite(file, "12345");
    fs::create_directory(subfolder);
    std::vector<std::wstring> names = { file, subfolder, folder / "missing.db", folder / "nofolder" / "missing.db", file.wstring() + L"\\below", folder / "bad?name",
                                        folder / "trailing. ", L"", L"relative-missing.db", L"NUL", folder / "THERE.DB", file.generic_wstring() };
    const fs::path link = folder / "link.db";
    if (CreateSymbolicLinkW(link.c_str(), (folder / "missing.db").c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) names.push_back(link);
    else puts("  INFO  no right to make symbolic links: a link to a missing file is not tested");
    int different = 0;
    for (const std::wstring& name : names)
    {
        WIN32_FILE_ATTRIBUTE_DATA shipped = {}, ours = {};
        SetLastError(0);
        const BOOL shippedFound = GetFileAttributesExW(name.c_str(), GetFileExInfoStandard, &shipped);
        const DWORD shippedError = shippedFound ? 0 : GetLastError();
        SetLastError(0);
        const BOOL oursFound = sqlfiles::AttributesOf(name.c_str(), GetFileExInfoStandard, &ours);
        const DWORD oursError = oursFound ? 0 : GetLastError();
        if (shippedFound == oursFound && shippedError == oursError && !memcmp(&shipped, &ours, sizeof ours)) continue;
        different++;
        printf("  INFO  \"%ls\": Windows %d error %lu, ours %d error %lu\n", name.c_str(), shippedFound, shippedError, oursFound, oursError);
    }
    Check(!different, "found, error and attributes are those of GetFileAttributesExW");
}

double MedianMicroseconds(const std::function<void()>& call)
{
    std::vector<double> times;
    for (int i = 0; i < 2000; i++)
    {
        const auto start = std::chrono::steady_clock::now();
        call();
        times.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count());
    }
    std::nth_element(times.begin(), times.begin() + times.size() / 2, times.end());
    return times[times.size() / 2];
}

struct Timing { double read, write; };
Timing Time(const fs::path& path)
{
    Database database(path);
    database.Run(Fill);
    return { MedianMicroseconds([&] { database.Run("SELECT v FROM t WHERE k = 77"); }), MedianMicroseconds([&] { database.Run("UPDATE t SET v = 'x' WHERE k = 77"); }) };
}

void TestRecovery(const fs::path& folder, const Interrupted& left, const std::string& before, const char* layer)
{
    const auto name = [&](const char* kind) { return folder / (std::string(kind) + "-" + layer + ".db"); };
    const fs::path atStart = name("start");
    Overwrite(atStart, left.database);
    const std::string torn = Contents(atStart);
    Overwrite(JournalOf(atStart), left.journal);
    {
        Database database(atStart);
        Check(database.Run(Sum) == before, (std::string(layer) + ": a journal left behind is rolled back when the database is opened").c_str());
    }
    Check(!fs::exists(JournalOf(atStart)) && Contents(atStart) != torn, "the database file is whole again and the journal gone");

    const fs::path open = name("open");
    Database database(open);
    database.Run(Fill);
    const bool readBefore = database.Run(Sum) == before;
    Overwrite(open, left.database);
    Overwrite(JournalOf(open), left.journal);
    Check(readBefore && database.Run(Sum) == before && !fs::exists(JournalOf(open)), "one that appears while the database is open is rolled back at the next read");
}
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::wstring game = L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\";
    SetDllDirectoryW((game + L"bin\\win64").c_str());
    g_dll = reinterpret_cast<unsigned char*>(LoadLibraryW((game + L"garrysmod\\bin\\win64\\client.dll").c_str()));
    Check(g_dll != nullptr, "client.dll loaded");
    if (!g_dll) return 1;
    const fs::path folder = fs::temp_directory_path() / ("sqlfilestest-" + std::to_string(GetCurrentProcessId()));
    fs::create_directory(folder);

    puts("shipped");
    const std::vector<std::string> expected = Session(folder / "a.db");
    const std::string database = Contents(folder / "a.db");
    Check(expected[0] == "0:" && expected[4].starts_with("19:") && expected[5].starts_with("1:"), "the statements work, and fail where they should");
    const Interrupted left = InterruptWrite(folder / "interrupted.db");
    std::string before;
    {
        Database whole(folder / "whole.db");
        whole.Run(Fill);
        before = whole.Run(Sum);
    }
    Check(!left.journal.empty() && left.database != Contents(folder / "whole.db"), "a write was interrupted with a part of it in the database");
    TestRecovery(folder, left, before, "shipped");
    const Timing shipped = Time(folder / "time-a.db");

    puts("changed");
    const char* const why = sqlfiles::Install(g_dll);
    Check(!why, why ? why : "installed over the known build");
    if (!why)
    {
        Check(sqlfiles::Install(g_dll) != nullptr, "not installed twice");
        TestAttributes(folder);
        Check(Session(folder / "b.db") == expected && Contents(folder / "b.db") == database, "the same rows, errors and database file");
        Check(sqlfiles::g_missing > 0 && sqlfiles::g_missing <= sqlfiles::g_asked, "SQLite asks through the changed entry");
        TestRecovery(folder, left, before, "changed");
        const Timing ours = Time(folder / "time-b.db");
        printf("  INFO  one row read: %.1f us shipped, %.1f us now; one row written: %.1f us shipped, %.1f us now\n", shipped.read, ours.read, shipped.write, ours.write);
        Check(!sqlfiles::Remove() && sqlfiles::At<sqlfiles::AttributesFn>(g_dll, sqlfiles::RvaAttributesEntry) == sqlfiles::g_shipped, "removal restores the entry");
        sqlfiles::g_asked = 0;
        Check(Session(folder / "c.db") == expected && !sqlfiles::g_asked, "and SQLite asks Windows itself again");
    }
    std::error_code ignored;   // a file left in the temp folder is no fault of the code tested
    fs::remove_all(folder, ignored);
    printf("%s\n", g_fail ? "FAILED" : "all passed");
    return g_fail != 0;
}
