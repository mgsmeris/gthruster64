// The files of an addon and the subscriptions of the workshop, compared with the stock object and the stock functions:
//  - the whitelist table in the stock module's memory against ours, and the verdict of the stock function (5B190) on a large set of
//    names against ours, for several creation times;
//  - packs mounted through slot 2 of our object: refused or accepted as the stock function says, with the lines the stock parser logs;
//    the packs are crafted ones and the .gma files of the installed game's workshop cache (only read);
//  - slot 25 (a subscription from Steam's details) and the pass of slot 1 over the subscriptions, on both objects. The stock object asks
//    Steam about every item, so the Steam interface its import table resolves is replaced by one that knows nothing for the duration.
// The stock Mount cannot run in this process (it waits for the Steam client), which is why the stock side of the pack tests is its
// whitelist function and the lines recorded in docs/fs-rewrite.md.
#include "whitelist.cpp"

namespace addon_index {

// Everything the engine's message functions print while a scope is open.
struct SpewCapture {
    using Output = int (*)(int, const char*);
    using SetOutput = void (*)(Output);
    using GetOutput = Output (*)();

    static std::vector<std::string>*& target() {
        static std::vector<std::string>* lines = nullptr;
        return lines;
    }
    static int record(int, const char* text) {
        if (target()) target()->push_back(text);
        return 1;   // SPEW_CONTINUE
    }

    explicit SpewCapture(std::vector<std::string>& lines) {
        const HMODULE tier0 = GetModuleHandleA("tier0.dll");
        set_ = reinterpret_cast<SetOutput>(tier0 ? GetProcAddress(tier0, "SpewOutputFunc") : nullptr);
        const auto get = reinterpret_cast<GetOutput>(tier0 ? GetProcAddress(tier0, "GetSpewOutputFunc") : nullptr);
        if (!set_ || !get) {
            set_ = nullptr;
            return;
        }
        previous_ = get();
        target() = &lines;
        set_(&record);
    }
    ~SpewCapture() {
        if (!set_) return;
        set_(previous_);
        target() = nullptr;
    }
    SpewCapture(const SpewCapture&) = delete;
    SpewCapture& operator=(const SpewCapture&) = delete;

private:
    SetOutput set_ = nullptr;
    Output previous_ = nullptr;
};

// The stock whitelist function and its table, in the stock module.
constexpr size_t kStockWhitelistRva = 0x5b190;
constexpr size_t kStockWhitelistTableRva = 0xd91b0;
constexpr size_t kStockTableStride = 0x20;

std::string stockVerdict(const Module& stock, const std::string& name, uint64_t creationTime) {
    using Function = void* (*)(void* result, const std::string& name, uint64_t creationTime);
    const auto function = reinterpret_cast<Function>(reinterpret_cast<char*>(stock.handle) + kStockWhitelistRva);
    alignas(16) unsigned char result[sizeof(std::string)] = {};
    function(result, name, creationTime);
    return reinterpret_cast<const std::string*>(result)->c_str();   // the stock string is left to the stock heap
}

std::vector<std::string> stockTable(const Module& stock) {
    std::vector<std::string> table;
    const char* at = reinterpret_cast<const char*>(stock.handle) + kStockWhitelistTableRva;
    for (const std::string* entry = reinterpret_cast<const std::string*>(at); !entry->empty();
         entry = reinterpret_cast<const std::string*>(reinterpret_cast<const char*>(entry) + kStockTableStride))
        table.push_back(entry->c_str());
    return table;
}

std::string lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// The names the whitelist is asked about: every pattern filled in a few ways, and the near misses around them.
std::vector<std::string> probeNames(const std::vector<std::string>& patterns) {
    std::vector<std::string> names;
    for (const std::string& pattern : patterns)
        for (const char* fill : {"a", "a/b", "", "a/b/c", "x_ttt", "a.lua"}) {
            std::string name;
            for (const char c : pattern) {
                if (c == '*') name += fill;
                else name += c;
            }
            names.push_back(name);
            names.push_back(name + "x");
            names.push_back("x" + name);
            names.push_back(name.substr(0, name.size() / 2));
        }
    const std::string odd[] = {"",
                               "lua/",
                               "lua/a.exe",
                               "lua/a.LUA",
                               "Lua/a.lua",
                               "lua\\a.lua",
                               "lua/a.lua.",
                               "lua/..\\a.lua",
                               "../lua/a.lua",
                               "lua/a b.lua",
                               "lua/a:b.lua",
                               "lua/a?b.lua",
                               "lua/a\"b.lua",
                               "lua/a<b.lua",
                               "lua/a>b.lua",
                               "lua/a|b.lua",
                               "lua/a*b.lua",
                               std::string("lua/a\x01.lua"),
                               std::string("lua/a\x1f.lua"),
                               std::string("lua/a\x7f.lua"),
                               "lua/\xc3\xa9.lua",
                               "lua/\x80.lua",
                               "lua/\xff\xfe.lua",
                               "gamemodes/a/a.txt",
                               "gamemodes/a/b/a.txt",
                               "gamemodes/a/b/c/a.txt",
                               "gamemodes/a/a.fgd",
                               "gamemodes/a/b/a.fgd",
                               "gamemodes/a/b/c/a.fgd",
                               "gamemodes/a/content/data/a.txt",
                               "gamemodes/a/content/maps/a_ttt.txt",
                               "gamemodes/a/content/maps/a.txt",
                               "gamemodes/a/content/data/b/c.txt",
                               "gamemodes/a/gamemode/init.lua",
                               "gamemodes/a/entities/weapons/w/shared.lua",
                               "data_static/a.json",
                               "shaders/fxc/a.vcs",
                               "resource/localization/en/a.properties",
                               "resource/localization/a.properties"};
    names.insert(names.end(), std::begin(odd), std::end(odd));
    return names;
}

constexpr uint64_t kCreationTimes[] = {0, 1, 1000, 0x65b9715e, 0x65b9715f, 0x65b97160, 0x65b97161, 1700000000, 0xffffffffull, UINT64_MAX};

void compareWhitelist(const SubsystemContext& context) {
    section("Addon file whitelist compared with the stock function");
    const std::vector<std::string> stockPatterns = stockTable(context.stock);
    const std::vector<std::string> ourPatterns(std::begin(g64fs::kAllowedFiles), std::end(g64fs::kAllowedFiles));
    expectEqual(ourPatterns.size(), stockPatterns.size(), "Whitelist: the table has the stock number of patterns");
    expect(ourPatterns == stockPatterns, "Whitelist: the patterns are the stock ones, in the stock order");
    if (ourPatterns != stockPatterns)
        for (size_t at = 0; at < std::min(ourPatterns.size(), stockPatterns.size()); ++at)
            if (ourPatterns[at] != stockPatterns[at]) printf("    pattern %zu: stock '%s' ours '%s'\n", at, stockPatterns[at].c_str(), ourPatterns[at].c_str());

    const std::vector<std::string> names = probeNames(stockPatterns);
    size_t checked = 0, allowed = 0, differences = 0;
    for (const std::string& name : names)
        for (const uint64_t time : kCreationTimes) {
            const std::string fromStock = stockVerdict(context.stock, name, time);
            const std::string fromOurs = g64fs::checkAddonFileName(name, time);
            ++checked;
            if (fromStock.empty()) ++allowed;
            if (fromStock != fromOurs && ++differences <= 10)
                printf("    '%s' at %llu: stock '%s' ours '%s'\n", name.c_str(), static_cast<unsigned long long>(time), fromStock.c_str(), fromOurs.c_str());
        }
    expectEqual(differences, size_t{0}, "Whitelist: " + std::to_string(checked) + " name and time pairs (" + std::to_string(allowed) + " allowed) give the stock verdict and text");
    expect(allowed > 100 && allowed < checked, "Whitelist: the probe set holds allowed and refused names");
}

// The whitelist as it was before the patterns' fixed ends were compared first: every pattern is copied and matched as a whole.
namespace whole_patterns {

std::string checkAddonFileName(std::string_view name, uint64_t creationTime) {
    for (const char character : name) {
        const auto codePoint = static_cast<uint32_t>(static_cast<int32_t>(static_cast<signed char>(character)));
        if (codePoint < 0x20 || g64fs::kForbiddenCharacters.find(character) != std::string_view::npos)
            return "Invalid filename: '" + std::string(name) + "': Code point " + std::to_string(codePoint);
    }
    const std::string text(name);
    for (const std::string_view pattern : g64fs::kAllowedFiles) {
        if (!g64fs::wildcardMatches(std::string(pattern).c_str(), text.c_str())) continue;
        if ((pattern == g64fs::kGamemodeTextFile || pattern == g64fs::kGamemodeMapFile) &&
            static_cast<size_t>(std::count(text.begin(), text.end(), '/')) > g64fs::kMostSlashesInShallowFile) continue;
        if ((pattern == g64fs::kLegacyDataFile || pattern == g64fs::kLegacyTttMapFile) && creationTime - 1 > g64fs::kLegacyCutOff) continue;
        return {};
    }
    return "File not on whitelist: " + text;
}

bool isAllowedMapPackFile(std::string_view name) {
    std::string text(name);
    for (char& character : text) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        if (character == '\\') character = '/';
    }
    if (text.find_first_of(g64fs::kForbiddenCharacters) != std::string::npos) return false;
    for (const std::string_view pattern : g64fs::kAllowedMapPackFiles)
        if (g64fs::wildcardMatches(std::string(pattern).c_str(), text.c_str())) return true;
    if (text.find('/') != std::string::npos) return false;
    for (const std::string_view extension : g64fs::kRootMapPackExtensions)
        if (text.ends_with(extension)) return true;
    return false;
}

}   // namespace whole_patterns

// Names put together from pieces of the patterns, with a wrong character here and there, NUL among them.
void compareWithWholePatterns() {
    section("Whitelists compared with the match of whole patterns");
    std::vector<std::string> pieces = {"a", "b/c", "x_ttt", ".", "..", "/", "\\", "A", " ", ":", "*", "?", "\xc3\xa9", "\x01", std::string(1, '\0')};
    const auto addPieces = [&pieces](std::string_view pattern) {
        while (true) {
            const size_t star = pattern.find('*');
            pieces.emplace_back(pattern.substr(0, star));
            if (star == std::string_view::npos) return;
            pattern.remove_prefix(star + 1);
        }
    };
    std::vector<std::string_view> patterns(std::begin(g64fs::kAllowedFiles), std::end(g64fs::kAllowedFiles));
    patterns.insert(patterns.end(), std::begin(g64fs::kAllowedMapPackFiles), std::end(g64fs::kAllowedMapPackFiles));
    for (const std::string_view pattern : patterns) addPieces(pattern);

    std::mt19937 random(20261226);
    const auto below = [&random](size_t limit) { return static_cast<size_t>(random()) % limit; };
    std::vector<std::string> names;
    for (int i = 0; i < 200000; ++i) {
        std::string name;
        if (i % 2) {
            for (const char c : patterns[below(patterns.size())]) {
                if (c == '*') name += pieces[below(pieces.size())];
                else name += c;
            }
            if (below(4) == 0) name.insert(below(name.size() + 1), pieces[below(pieces.size())]);
        } else {
            for (size_t count = 1 + below(4); count > 0; --count) name += pieces[below(pieces.size())];
        }
        names.push_back(std::move(name));
    }
    size_t differences = 0, allowed = 0, allowedInMaps = 0;
    for (const std::string& name : names) {
        for (const uint64_t time : {uint64_t{0}, uint64_t{1000}, uint64_t{1700000000}}) {
            const std::string answer = g64fs::checkAddonFileName(name, time);
            allowed += answer.empty();
            differences += answer != whole_patterns::checkAddonFileName(name, time);
        }
        const bool inMap = g64fs::isAllowedMapPackFile(name);
        allowedInMaps += inMap;
        differences += inMap != whole_patterns::isAllowedMapPackFile(name);
    }
    expectEqual(differences, size_t{0}, "Whitelists: " + std::to_string(names.size()) + " names give the same answers and texts (" + std::to_string(allowed) + " addon and " +
                                            std::to_string(allowedInMaps) + " map pack verdicts allow)");
    expect(allowed > 1000 && allowedInMaps > 1000, "Whitelists: allowed names are among them");

    // The files of an ordinary addon.
    std::vector<std::string> addon;
    for (int i = 0; i < 2500; ++i)
        for (const char* form : {"materials/models/player/pack/body_%d.vmt", "materials/models/player/pack/body_%d.vtf", "models/player/pack/one_%d.mdl", "sound/pack/step_%d.wav"}) {
            char name[96];
            std::snprintf(name, sizeof name, form, i);
            addon.push_back(name);
        }
    // The best of several rounds: the first of them pays for a cold cache.
    constexpr int kRounds = 10;
    double milliseconds[2] = {1e9, 1e9};
    size_t accepted[2] = {};
    for (int round = 0; round < 2 * kRounds; ++round) {
        const int ours = round % 2;
        accepted[ours] = 0;
        const auto started = std::chrono::steady_clock::now();
        for (const std::string& name : addon) accepted[ours] += (ours ? g64fs::checkAddonFileName(name, 0) : whole_patterns::checkAddonFileName(name, 0)).empty();
        milliseconds[ours] = std::min(milliseconds[ours], std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    }
    printf("  %zu names of an addon: %.2f ms with whole patterns, %.2f ms now\n", addon.size(), milliseconds[0], milliseconds[1]);
    expect(accepted[0] == addon.size() && accepted[1] == addon.size(), "Whitelists: the addon's names are allowed");
}

// The map pack whitelist (stock 0x17930, a member that never reads its object). The parser (0x2038A-0x203D3) hands it every
// central directory entry, directories included, with slashes turned to backslashes, and prints "BSP embedded file failed
// whitelist check" for each refusal: a map whose zip lists its folders gets one line per folder from stock too, so ours must
// refuse and allow exactly the same names, folder entries among them.
constexpr size_t kStockMapPackWhitelistRva = 0x17930;

void compareMapPackWhitelist(const SubsystemContext& context) {
    section("Map pack whitelist compared with the stock function");
    using Function = bool (*)(void* fileSystem, const char* name);
    const auto stock = reinterpret_cast<Function>(reinterpret_cast<char*>(context.stock.handle) + kStockMapPackWhitelistRva);
    std::vector<std::string> names = {"materials\\", "materials\\models\\", "maps\\", "sound\\", "models\\", "scripts\\", "resource\\",
                                      "maps\\graphs\\", "materials\\maps\\rp_x\\", "\\", "a\\", "lua\\", "materials", "MATERIALS\\",
                                      "materials\\a.vmt", "materials\\a.vtf", "materials\\maps\\rp_x\\c0_0_0.vmt", "models\\a.mdl",
                                      "sound\\a.wav", "a.txt", "a.vmt", "lua\\a.lua", "maps\\a.nav", "maps\\graphs\\a.ain", "a b.vmt",
                                      "materials\\a:b.vmt", "particles\\a.pcf", "resource\\a.res", "scripts\\a.txt"};
    size_t differences = 0, folders = 0, foldersAllowed = 0;
    for (const std::string& name : names) {
        const bool fromStock = stock(nullptr, name.c_str());
        const bool fromOurs = g64fs::isAllowedMapPackFile(name);
        if (!name.empty() && name.back() == '\\') {
            ++folders;
            foldersAllowed += fromStock;
        }
        if (fromStock != fromOurs && ++differences <= 10)
            printf("    '%s': stock %s, ours %s\n", name.c_str(), fromStock ? "allowed" : "refused", fromOurs ? "allowed" : "refused");
    }
    printf("  %zu folder entries, %zu allowed by stock\n", folders, foldersAllowed);
    expectEqual(differences, size_t{0}, "Map pack whitelist: " + std::to_string(names.size()) + " names, folders among them, give the stock verdict");
}

// ---------------------------------------------------------------------------------------------
// Packs mounted through slot 2

struct MountOutcome {
    bool mounted = false;
    std::vector<std::string> lines;
};

MountOutcome mountOn(const AddonObjectView& view, const std::string& path, uint64_t creationTime) {
    using Mount = bool (*)(void*, const std::string&, std::vector<std::string>*, uint64_t, uint64_t, int);
    MountOutcome outcome;
    SpewCapture capture(outcome.lines);
    outcome.mounted = reinterpret_cast<Mount>((*reinterpret_cast<void***>(view.object))[2])(view.object, path, nullptr, 0, creationTime, 2);
    return outcome;
}

// What the stock parser prints for a pack whose entries have these names, from the stock verdicts of the whitelist.
struct Expectation {
    bool mounted = true;
    std::vector<std::string> lines;
};

Expectation expectedForNames(const Module& stock, const std::string& path, const std::string& title, const std::vector<std::string>& names, uint64_t time) {
    Expectation expectation;
    for (const std::string& name : names) {
        const std::string verdict = stockVerdict(stock, lower(name), time);
        if (verdict.empty()) continue;
        expectation.mounted = false;
        expectation.lines = {"Not loading addon '" + title + "' - " + verdict + "\n", "Couldn't mount file [" + path + "]\n"};
        break;
    }
    return expectation;
}

struct PackCase {
    std::string label;
    std::vector<fixtures::GmaFile> files;
    uint64_t time;
};

// The names of a GMA file, read with the layout of the format (nothing of the DLLs is used).
bool readGmaNames(const std::string& bytes, std::string& title, uint64_t& stamp, std::vector<std::string>& names) {
    size_t at = 0;
    const auto need = [&](size_t count) { return at + count <= bytes.size(); };
    const auto text = [&](std::string& out) {
        const size_t end = bytes.find('\0', at);
        if (end == std::string::npos) return false;
        out = bytes.substr(at, end - at);
        at = end + 1;
        return true;
    };
    if (bytes.size() < 24 || bytes.compare(0, 4, "GMAD") != 0) return false;
    const uint8_t version = static_cast<uint8_t>(bytes[4]);
    std::memcpy(&stamp, bytes.data() + 13, sizeof stamp);
    at = 21;
    std::string scratch;
    if (version > 1)
        for (;;) {
            if (!text(scratch)) return false;
            if (scratch.empty()) break;
        }
    if (!text(title) || !text(scratch) || !text(scratch) || !need(4)) return false;
    at += 4;
    for (;;) {
        if (!need(4)) return false;
        uint32_t number;
        std::memcpy(&number, bytes.data() + at, 4);
        at += 4;
        if (number == 0) return true;
        std::string name;
        if (!text(name) || !need(12)) return false;
        at += 12;
        names.push_back(name);
    }
}

void compareMounts(const SubsystemContext& context, const AddonObjectView& ours) {
    section("Addon packs mounted through slot 2, judged by the stock whitelist");
    const fs::path folder = fs::temp_directory_path() / ("g64index" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(folder);
    const std::string title = "Test addon";   // the title fixtures::buildGmaHeader writes

    const std::vector<PackCase> cases = {
        {"a lua file", {{"lua/autorun/a.lua", "x"}}, 1700000000},
        {"a file of every kind", {{"lua/a.lua", "x"}, {"models/a.mdl", "x"}, {"materials/a.vmt", "x"}, {"sound/a.wav", "x"}, {"maps/a.bsp", "x"}}, 1700000000},
        {"capitals in the names", {{"Lua/Autorun/A.LUA", "x"}}, 1700000000},
        {"backslashes", {{"lua\\autorun\\a.lua", "x"}}, 1700000000},
        {"an executable", {{"lua/a.exe", "x"}}, 1700000000},
        {"an executable behind good files", {{"lua/a.lua", "x"}, {"models/a.mdl", "x"}, {"bin/a.dll", "x"}}, 1700000000},
        {"a file outside every folder", {{"a.lua", "x"}}, 1700000000},
        {"a dll at the top", {{"client.dll", "x"}}, 1700000000},
        {"a colon in the name", {{"lua/a:b.lua", "x"}}, 1700000000},
        {"a question mark in the name", {{"lua/a?b.lua", "x"}}, 1700000000},
        {"a pipe in the name", {{"lua/a|b.lua", "x"}}, 1700000000},
        {"a control character in the name", {{std::string("lua/a\x01.lua"), "x"}}, 1700000000},
        {"a high byte in the name", {{"lua/\xe9.lua", "x"}}, 1700000000},
        {"a gamemode file", {{"gamemodes/a/a.txt", "x"}, {"gamemodes/a/gamemode/init.lua", "x"}}, 1700000000},
        {"a deep gamemode text file", {{"gamemodes/a/b/c/a.txt", "x"}}, 1700000000},
        {"a legacy data file before the cut-off", {{"gamemodes/a/content/data/a.txt", "x"}}, 1700000000},
        {"a legacy data file after the cut-off", {{"gamemodes/a/content/data/a.txt", "x"}}, 1800000000},
        {"a legacy data file without a time", {{"gamemodes/a/content/data/a.txt", "x"}}, 0},
        {"a ttt map text file after the cut-off", {{"gamemodes/a/content/maps/a_ttt.txt", "x"}}, 1800000000},
        {"the same file twice", {{"lua/a.lua", "x"}, {"lua/a.lua", "y"}}, 1700000000},
        {"the same file in two cases", {{"lua/a.lua", "x"}, {"LUA/A.LUA", "y"}}, 1700000000},
        {"a data_static json", {{"data_static/a.json", "x"}}, 1700000000},
    };
    int index = 0;
    for (const PackCase& test : cases) {
        const fs::path pack = folder / ("case" + std::to_string(index++) + ".gma");
        writeFile(pack, fixtures::buildGma(test.files));
        std::vector<std::string> names;
        for (const fixtures::GmaFile& file : test.files) names.push_back(file.path);
        const std::string path = pack.string();
        const Expectation wanted = expectedForNames(context.stock, path, title, names, test.time);
        const MountOutcome got = mountOn(ours, path, test.time);
        expectEqual(got.mounted, wanted.mounted, "Index: " + test.label + (wanted.mounted ? " mounts" : " is refused"));
        if (!wanted.mounted) {
            expect(got.lines == wanted.lines, "Index: " + test.label + " is refused with the stock lines");
            if (got.lines != wanted.lines) {
                for (const std::string& line : wanted.lines) printf("    stock: %s", line.c_str());
                for (const std::string& line : got.lines) printf("    ours:  %s", line.c_str());
            }
        } else {
            expect(got.lines.empty(), "Index: " + test.label + " logs nothing");
        }
        ours.call<bool>(0);
    }

    // Packs the parser refuses for another reason, with the line each one logs.
    const auto entry = [](uint64_t size, const std::string& name) {
        std::string record;
        fixtures::appendLittleEndian(record, 1, 4);
        record += name + '\0';
        fixtures::appendLittleEndian(record, size, 8);
        fixtures::appendLittleEndian(record, 0, 4);
        return record;
    };
    const std::string header = fixtures::buildGmaHeader(fixtures::GmaOptions());
    const std::string good = fixtures::buildGma({{"lua/a.lua", "abc"}});
    const struct {
        const char* label;
        std::string bytes;
        std::string line;   // %s stands for the path of the pack
    } refusals[] = {
        {"an empty file", "", "Not loading addon '%s' - file is empty?\n"},
        {"a file of 20 bytes", good.substr(0, 20), "Not loading addon '%s' - file is too small?\n"},
        {"a wrong magic", "XMAD" + good.substr(4), "Not loading addon '%s' - addon header invalid\n"},
        {"data cut short", good.substr(0, good.size() - 6), "Not loading addon 'Test addon' - Malformed .gma file\n"},
        {"a file of 2000000001 bytes", header + entry(2000000001ull, "lua/a.lua") + std::string(4, '\0') + "abc",
         "Not loading addon 'Test addon' - lua/a.lua is too large! (1.9 GB)\n"},
        {"a file of 3 GB", header + entry(3ull << 30, "lua/a.lua") + std::string(4, '\0') + "abc", "Not loading addon 'Test addon' - lua/a.lua is too large! (3.0 GB)\n"},
        {"a name off the whitelist after a good one", header + entry(3, "lua/a.lua") + entry(3, "x.exe") + std::string(4, '\0') + "abcabc",
         "Not loading addon 'Test addon' - File not on whitelist: x.exe\n"},
    };
    for (const auto& refusal : refusals) {
        const fs::path pack = folder / ("refused" + std::to_string(index++) + ".gma");
        writeFile(pack, refusal.bytes);
        const std::string path = pack.string();
        std::string wantedFirst = refusal.line;
        const size_t at = wantedFirst.find("%s");
        if (at != std::string::npos) wantedFirst.replace(at, 2, path);
        const MountOutcome got = mountOn(ours, path, 1700000000);
        const bool logged = got.lines.size() == 2 && got.lines[0] == wantedFirst && got.lines[1] == "Couldn't mount file [" + path + "]\n";
        expect(!got.mounted, std::string("Index: ") + refusal.label + " is refused");
        expect(logged, std::string("Index: ") + refusal.label + " logs the stock lines");
        if (!logged) {
            printf("    wanted: %s", wantedFirst.c_str());
            for (const std::string& line : got.lines) printf("    got:    %s", line.c_str());
        }
    }
    const std::string missingPath = (folder / "missing.gma").string();
    const MountOutcome missing = mountOn(ours, missingPath, 0);
    expect(!missing.mounted && missing.lines.size() == 2 && missing.lines[0] == "Not loading addon '" + missingPath + "' - file doesn't exist\n",
           "Index: a missing file logs the stock line");

    // A mounted pack serves its files; a second one over it takes the names over, and forgetting both leaves nothing.
    const fs::path first = folder / "first.gma", second = folder / "second.gma";
    writeFile(first, fixtures::buildGma({{"lua/autorun/index_test.lua", "first"}, {"lua/autorun/only_first.lua", "x"}}));
    writeFile(second, fixtures::buildGma({{"lua/autorun/index_test.lua", "second"}}));
    expect(mountOn(ours, first.string(), 1700000000).mounted && mountOn(ours, second.string(), 1700000000).mounted, "Index: two packs with a common file mount");
    expectText(context.oursApi.readAll("lua/autorun/index_test.lua", "GAME"), "second", "Index: the pack mounted last serves a common file");
    expectText(context.oursApi.readAll("lua/autorun/only_first.lua", "GAME"), "x", "Index: the file only the first pack has is still served");
    ours.call<bool>(0);
    expect(!context.oursApi.exists("lua/autorun/index_test.lua", "GAME"), "Index: forgetting the addons removes their files");

    // Many packs, as a server with a few hundred addons has them: what a mount costs as the packs before it add up, and a
    // pack mounted a second time still serves its files.
    {
        constexpr int kPacks = 300, kFiles = 1000, kSample = 20;
        std::vector<std::string> paths;
        for (int p = 0; p < kPacks; ++p) {
            std::vector<fixtures::GmaFile> files;
            for (int f = 0; f < kFiles; ++f) files.push_back({"materials/pack" + std::to_string(p) + "/texture" + std::to_string(f) + ".vmt", "x"});
            const fs::path pack = folder / ("many" + std::to_string(p) + ".gma");
            writeFile(pack, fixtures::buildGma(files));
            paths.push_back(pack.string());
        }
        LARGE_INTEGER frequency, start, end;
        QueryPerformanceFrequency(&frequency);
        double firstMs = 0, lastMs = 0;
        bool allMounted = true;
        for (int p = 0; p < kPacks; ++p) {
            QueryPerformanceCounter(&start);
            allMounted &= mountOn(ours, paths[static_cast<size_t>(p)], 1700000000).mounted;
            QueryPerformanceCounter(&end);
            const double ms = static_cast<double>(end.QuadPart - start.QuadPart) * 1e3 / static_cast<double>(frequency.QuadPart);
            if (p < kSample) firstMs += ms / kSample;
            if (p >= kPacks - kSample) lastMs += ms / kSample;
        }
        expect(allMounted, "Index: 300 packs of 1000 files mount");
        expect(mountOn(ours, paths[0], 1700000000).mounted, "Index: the first pack mounts a second time");
        expect(context.oursApi.exists("materials/pack0/texture5.vmt", "GAME") && context.oursApi.exists("materials/pack299/texture5.vmt", "GAME"),
               "Index: its files and the other packs' files are served");
        // Known issue 5: the stock DLL took about 5.5 ms for each of about 20 first opens into a pack mounted at run time. Here the
        // file table was indexed at the mount and the pack's handle stays open, so a first open is a lookup and one read.
        {
            const std::string fresh = (folder / "fresh.gma").string();
            std::vector<fixtures::GmaFile> files;
            for (int f = 0; f < kFiles; ++f) files.push_back({"models/fresh/part" + std::to_string(f) + ".vtx", std::string(4096, 'v')});
            writeFile(fresh, fixtures::buildGma(files));
            expect(mountOn(ours, fresh, 1700000000).mounted, "Index: a pack mounted at run time over 300 others mounts");
            double worstMs = 0, totalMs = 0;
            bool allRead = true;
            for (int f = 0; f < kSample; ++f) {
                const std::string name = "models/fresh/part" + std::to_string(f * 37) + ".vtx";
                QueryPerformanceCounter(&start);
                const std::string bytes = context.oursApi.readAll(name.c_str(), "GAME");
                QueryPerformanceCounter(&end);
                const double ms = static_cast<double>(end.QuadPart - start.QuadPart) * 1e3 / static_cast<double>(frequency.QuadPart);
                worstMs = std::max(worstMs, ms);
                totalMs += ms;
                allRead &= bytes == std::string(4096, 'v');
            }
            expect(allRead, "Index: first opens into the new pack read its files");
            expect(worstMs < 1.0, "Index: no first open into a pack mounted at run time takes a millisecond");
            printf("  first open and read of %d files of a pack mounted at run time: %.3f ms each on average, %.3f ms the slowest\n", kSample,
                   totalMs / kSample, worstMs);
        }
        QueryPerformanceCounter(&start);
        ours.call<bool>(0);
        QueryPerformanceCounter(&end);
        expect(!context.oursApi.exists("materials/pack299/texture5.vmt", "GAME"), "Index: forgetting all packs removes their files");
        printf("  mount of a 1000-file pack: %.2f ms with none mounted before, %.2f ms with %d mounted; forgetting all %d: %.1f ms\n", firstMs, lastMs,
               kPacks - kSample, kPacks, static_cast<double>(end.QuadPart - start.QuadPart) * 1e3 / static_cast<double>(frequency.QuadPart));
    }

    // The .gma files of the installed game's workshop cache are read only: every one is judged by the stock whitelist.
    const fs::path cache = context.install / "garrysmod" / "cache" / "workshop";
    size_t real = 0, realRefused = 0, realDifferent = 0;
    std::error_code error;
    for (const fs::directory_entry& item : fs::directory_iterator(cache, error)) {
        if (item.path().extension() != ".gma" || real >= 60 || item.file_size(error) > (24u << 20)) continue;
        std::ifstream stream(item.path(), std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
        std::string packTitle;
        uint64_t stamp = 0;
        std::vector<std::string> names;
        if (!readGmaNames(bytes, packTitle, stamp, names)) continue;
        ++real;
        const std::string path = item.path().string();
        const Expectation wanted = expectedForNames(context.stock, path, packTitle, names, stamp);
        const MountOutcome got = mountOn(ours, path, stamp);
        if (!wanted.mounted) ++realRefused;
        if (got.mounted != wanted.mounted || (!wanted.mounted && got.lines != wanted.lines) || (wanted.mounted && !got.lines.empty())) {
            ++realDifferent;
            printf("    %s: stock %s, ours %s\n", path.c_str(), wanted.mounted ? "mounts" : "refuses", got.mounted ? "mounts" : "refuses");
            for (const std::string& line : got.lines) printf("      ours: %s", line.c_str());
        }
        ours.call<bool>(0);
    }
    printf("  %zu workshop packs read (%zu refused by the stock whitelist)\n", real, realRefused);
    expectEqual(realDifferent, size_t{0}, "Index: the workshop packs of the game folder are accepted and refused as the stock whitelist says");

    closeCachedFolders();
    std::error_code ignored;
    fs::remove_all(folder, ignored);
}

// ---------------------------------------------------------------------------------------------
// Steam answers "nothing known" for the stock module

uint64_t fakeUgcMethod() { return 0; }
void* g_fakeUgcVtable[128];
void* g_fakeUgc = g_fakeUgcVtable;
void*& fakeInterfaceSlot() {
    static void* slot = &g_fakeUgc;
    return slot;
}
void* fakeFindOrCreateUserInterface(int, const char*) { return &g_fakeUgc; }
int fakeGetHSteamUser() { return 1; }
// SteamInternal_ContextInit hands back the slot the interface pointer sits in; a process without Steam never fills it.
void* fakeContextInit(void*) { return &fakeInterfaceSlot(); }

constexpr size_t kStockContextInitImportRva = 0xaf438;
constexpr size_t kStockFindInterfaceImportRva = 0xaf440;
constexpr size_t kStockGetUserImportRva = 0xaf478;

// Replaces the two imports of the stock module that the Steam interface comes from; restores them when it goes out of scope.
class StockSteamFake {
public:
    explicit StockSteamFake(const Module& stock) {
        for (void*& method : g_fakeUgcVtable) method = reinterpret_cast<void*>(&fakeUgcMethod);
        base_ = reinterpret_cast<char*>(stock.handle);
        patch(kStockContextInitImportRva, reinterpret_cast<void*>(&fakeContextInit), contextOriginal_);
        patch(kStockFindInterfaceImportRva, reinterpret_cast<void*>(&fakeFindOrCreateUserInterface), findOriginal_);
        patch(kStockGetUserImportRva, reinterpret_cast<void*>(&fakeGetHSteamUser), userOriginal_);
    }
    ~StockSteamFake() {
        void* ignored = nullptr;
        patch(kStockContextInitImportRva, contextOriginal_, ignored);
        patch(kStockFindInterfaceImportRva, findOriginal_, ignored);
        patch(kStockGetUserImportRva, userOriginal_, ignored);
    }
    StockSteamFake(const StockSteamFake&) = delete;
    StockSteamFake& operator=(const StockSteamFake&) = delete;

private:
    void patch(size_t rva, void* replacement, void*& original) {
        void** const slot = reinterpret_cast<void**>(base_ + rva);
        DWORD old = 0;
        VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
        original = *slot;
        *slot = replacement;
        VirtualProtect(slot, sizeof(void*), old, &old);
    }
    char* base_ = nullptr;
    void* contextOriginal_ = nullptr;
    void* findOriginal_ = nullptr;
    void* userOriginal_ = nullptr;
};

// ---------------------------------------------------------------------------------------------
// Slot 25 and slot 1

constexpr size_t kDetailsBytes = 0x2638;

struct Details {
    std::vector<unsigned char> bytes = std::vector<unsigned char>(kDetailsBytes, 0);

    template <class Value>
    void set(size_t offset, Value value) { std::memcpy(bytes.data() + offset, &value, sizeof value); }
    void text(size_t offset, const std::string& value) { std::memcpy(bytes.data() + offset, value.c_str(), value.size() + 1); }

    Details(uint64_t id, const std::string& title, const std::string& tags) {
        set<uint64_t>(0, id);
        set<uint32_t>(0x14, 4000);   // the consumer app: Garry's Mod
        text(0x18, title);
        set<uint64_t>(0x1fe0, 76561198000000001ull);
        set<uint32_t>(0x1fe8, 1500000000);   // created
        set<uint32_t>(0x1fec, 1600000000);   // updated
        set<uint32_t>(0x1ff0, 1650000000);   // added to the user's list
        text(0x1ffb, tags);
        set<uint64_t>(0x2400, 0x1111);
        set<uint64_t>(0x2408, 0x2222);
        set<uint32_t>(0x2514, 12345);
    }
};

std::string describeAddonLists(const AddonObjectView& view) {
    const auto text = [](const char* node, size_t offset) { return addonNodeText(node, offset); };
    const auto number = [](const char* node, size_t offset, size_t size) {
        uint64_t value = 0;
        std::memcpy(&value, node + offset, size);
        return std::to_string(value);
    };
    std::string out = "subscribed:";
    for (const char* node : view.nodes(0x48)) {
        out += text(node, 0x10) + "|" + text(node, 0x30) + "|" + text(node, 0x50) + "|" + text(node, 0x70);
        for (const auto& [offset, size] : {std::pair<size_t, size_t>{0x90, 4}, {0x94, 4}, {0x98, 8}, {0xa0, 8}, {0xa8, 8}, {0xb0, 4}, {0xb8, 8}, {0xc0, 4},
                                           {0xc4, 1}, {0xc5, 1}, {0xc6, 1}, {0xc7, 1}, {0xc8, 1}})
            out += "|" + number(node, offset, size);
        out += ";";
    }
    out += " others:";
    for (const char* node : view.nodes(0x68)) {
        out += text(node, 0x10) + "|" + text(node, 0x30);
        for (const auto& [offset, size] : {std::pair<size_t, size_t>{0x50, 4}, {0x58, 8}, {0x60, 8}, {0x68, 1}, {0x69, 1}})
            out += "|" + number(node, offset, size);
        out += ";";
    }
    return out;
}

struct SlotResult {
    std::string lists;
    std::vector<std::string> lines;
};

void compareDetails(const SubsystemContext& context, const AddonObjectView& stock, const AddonObjectView& ours) {
    section("Addon slot 25 and slot 1 compared with the stock object");
    if (!(*reinterpret_cast<void***>(ours.object))[19]) {
        printf("  (slot 19 of our object is not registered in this build: the details are not compared)\n");
        return;
    }
    StockSteamFake fake(context.stock);
    const std::string gameFolder = (context.install / "garrysmod").string();
    const InstalledGame stockGame(context.stock, context.stockApi, gameFolder, kFakeContentFolder);
    const InstalledGame oursGame(context.ours, context.oursApi, gameFolder, kFakeContentFolder);

    const auto run = [](const AddonObjectView& view, const std::function<void()>& action) {
        SlotResult result;
        {
            SpewCapture capture(result.lines);
            action();
        }
        result.lists = describeAddonLists(view);
        return result;
    };
    const auto both = [&](const std::string& what, const std::function<void(const AddonObjectView&)>& action) {
        const SlotResult fromStock = run(stock, [&] { action(stock); });
        const SlotResult fromOurs = run(ours, [&] { action(ours); });
        expect(fromStock.lists == fromOurs.lists, "Details: " + what + ": the lists agree");
        expect(fromStock.lines == fromOurs.lines, "Details: " + what + ": the same lines are logged");
        if (fromStock.lists != fromOurs.lists) printf("    stock: %s\n    ours:  %s\n", fromStock.lists.c_str(), fromOurs.lists.c_str());
        if (fromStock.lines != fromOurs.lines) {
            for (const std::string& line : fromStock.lines) printf("    stock: %s", line.c_str());
            for (const std::string& line : fromOurs.lines) printf("    ours:  %s", line.c_str());
        }
    };
    const auto add = [&](const std::string& what, Details details) {
        both(what, [&](const AddonObjectView& view) { view.call<void>(25, details.bytes.data()); });
    };

    add("an addon", Details(9001, "A plain addon", "Fun,addon"));
    add("tags in capitals", Details(9002, "Capitals", "ADDON,Fun"));
    add("an addon tag alone (not accepted without a comma)", Details(9003, "Alone", "addon"));
    add("a server content tag alone (not accepted without a comma)", Details(9004, "Content", "servercontent"));
    add("a server content item among tags", Details(9005, "Content", "Fun,servercontent,Roleplay"));
    add("an item without a tag", Details(9006, "Untagged", ""));
    add("an item with unrelated tags", Details(9007, "Unrelated", "Fun,Roleplay"));
    add("a dupe", Details(9008, "A dupe", "dupe"));
    add("a save", Details(9009, "A save", "Fun,save"));
    add("a demo", Details(9010, "A demo", "demo,Fun"));
    add("a dupe added again", Details(9008, "A dupe renamed", "dupe"));
    add("an addon added again", Details(9001, "A plain addon renamed", "Fun,addon"));
    add("a tag that only contains a kind", Details(9011, "Substring", "dupes,savegame,demolition"));
    add("a title with line breaks", Details(9012, "Two\r\nlines\n", "addon"));
    add("an empty title", Details(9013, "", "addon"));
    {
        Details banned(9014, "Banned", "addon");
        banned.set<uint8_t>(0x1ff8, 1);
        add("a banned item", banned);
    }
    {
        Details wrongApp(9015, "Other game", "addon");
        wrongApp.set<uint32_t>(0x14, 220);
        add("an item of another game", wrongApp);
    }
    {
        Details wrongType(9016, "Collection", "addon");
        wrongType.set<int32_t>(0xc, 1);
        add("an item that is not a community item", wrongType);
    }

    // Slot 1 walks the subscriptions: ones with an error are skipped, ones without a file to read count as mounted, and a legacy
    // addon whose file is missing is reported (its cache file is removed, there is none).
    AddonRecord withFile;
    withFile.name = "Legacy item";
    withFile.cachePath = "cache/workshop/990001.gma";
    withFile.workshopId = 990001;
    withFile.flagB5 = 1;
    withFile.flagB7 = 1;
    AddonRecord withError = withFile;
    withError.name = "Broken item";
    withError.cachePath = "cache/workshop/990002.gma";
    withError.workshopId = 990002;
    withError.error = "Bad consumer AppID";
    AddonRecord notDownloaded = withFile;
    notDownloaded.name = "Waiting item";
    notDownloaded.cachePath = "";
    notDownloaded.workshopId = 990003;
    notDownloaded.flagB5 = 0;
    notDownloaded.flagB7 = 0;
    for (const AddonRecord* record : {&withFile, &withError, &notDownloaded})
        both("a subscription is added", [&](const AddonObjectView& view) { view.call<void>(14, record); });
    both("slot 1 over the subscriptions", [&](const AddonObjectView& view) { view.call<void>(1); });
    expectEqual(stock.call<bool>(29), ours.call<bool>(29), "Details: slot 29 reports the same after slot 1");

    // Slot 12 on the ids added above.
    for (const uint64_t id : {uint64_t{9001}, uint64_t{9008}, uint64_t{9009}, uint64_t{9013}, uint64_t{990001}, uint64_t{424242}, uint64_t{0}})
        expectEqual(ours.call<bool>(12, id), stock.call<bool>(12, id), "Details: slot 12 agrees for id " + std::to_string(id));
}

}   // namespace addon_index

void compareAddonIndex(const SubsystemContext& context) {
    const AddonObjectView stock{context.stockApi.callMain<void**>(slot::GetAddonSystem)};
    const AddonObjectView ours{context.oursApi.callMain<void**>(slot::GetAddonSystem)};
    addon_index::compareWhitelist(context);
    addon_index::compareMapPackWhitelist(context);
    addon_index::compareWithWholePatterns();
    addon_index::compareMounts(context, ours);
    addon_index::compareDetails(context, stock, ours);
}
