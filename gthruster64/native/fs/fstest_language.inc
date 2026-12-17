// The language object compared with the stock object (main slot 118) on the real game folder. A generated properties file with the
// escape and continuation cases is mounted for both; the game folder is only read. The stock calls that need the console system
// (slot 4, and the console variable parts of slot 0) are not made on the stock side.
#include "fstest_subsystem_calls.inc"

using PhraseMap = std::map<std::string, std::wstring>;

// The stock map is an MSVC std::map like ours, so both are read with the same type.
const PhraseMap& phrasesOf(const void* object) { return *reinterpret_cast<const PhraseMap*>(static_cast<const char*>(object) + 8); }

struct LocalizeResult {
    bool found = false;
    std::wstring text;
    bool operator==(const LocalizeResult&) const = default;
};

LocalizeResult localizeWith(void* object, const char* key, int count) {
    std::vector<wchar_t> buffer(static_cast<size_t>(count) + 1, L'#');
    LocalizeResult result;
    result.found = callSubsystem<bool>(object, 3, key, buffer.data(), count);
    if (result.found) result.text.assign(buffer.data(), wcsnlen(buffer.data(), static_cast<size_t>(count)));
    // The destination is zeroed up to `count` characters and not touched after that.
    if (result.found && buffer[static_cast<size_t>(count)] != L'#') result.text += L"<overrun>";
    return result;
}

void compareLanguage(const SubsystemContext& context) {
    section("Language object compared with the stock object");
    const FakeConsole console(context.stock);
    void* const stock = context.stockApi.callMain<void*>(slot::GetLanguage);
    void* const ours = context.oursApi.callMain<void*>(slot::GetLanguage);
    expectEqual(stringAt(stock, 0x18), stringAt(ours, 0x18), "Language: the code starts the same");
    expectEqual(phrasesOf(stock).size(), phrasesOf(ours).size(), "Language: the phrase map starts the same");

    const fs::path folder = fs::temp_directory_path() / ("g64lang" + std::to_string(GetCurrentProcessId()));
    const char* const crlf = "\r\n";
    std::string properties;
    for (const char* line : {
             "# a comment", "Plain=Hello", "Spaces = padded ", "Esc=A\\u0041\\u00e9\\nB", "Bad=\\u00zz!", "Cont=one \\", "\ttwo \\", "  three",
             "Even=x\\\\", "After=y", "Lone=a\\qb", "Dup=first", "Dup=second", "Empty=", "=nokey", " leading=v", "Equals=a=b=c", "#Hash=no",
             "Tail=ends with a backslash\\"})
        properties += std::string(line) + crlf;
    writeFile(folder / "resource" / "localization" / "en" / "g64test.properties", properties);
    context.stockApi.addSearchPath(folder.string(), "GAME", AddType::ToHead);
    context.oursApi.addSearchPath(folder.string(), "GAME", AddType::ToHead);

    const auto setByName = [&](const char* name) {
        onBoth("SetLanguageByName", stock, ours, [&](void* object) { callSubsystem<void>(object, 1, name); });
    };
    const auto sameState = [&](const std::string& what) {
        expectEqual(stringAt(stock, 0x18), stringAt(ours, 0x18), "Language: the code after " + what);
        expect(phrasesOf(stock) == phrasesOf(ours), "Language: the phrases after " + what);
    };

    setByName("english");
    sameState("english");
    const PhraseMap& phrases = phrasesOf(ours);
    expect(phrases.size() > 100, "Language: the English files of the game are loaded");
    const auto phrase = [&](const char* key) {
        const auto found = phrases.find(key);
        return found == phrases.end() ? std::wstring(L"<none>") : found->second;
    };
    expect(phrase("Plain") == L"Hello" && phrase("Spaces ") == L" padded " && phrase("After") == L"y", "Language: plain values keep their spaces");
    expect(phrase("Esc") == L"AA\u00e9\nB", "Language: \\u escapes and \\n");
    expect(phrase("Cont") == L"one two three", "Language: a continued value joins its lines without the leading blanks");
    expect(phrase("Even") == L"x" && phrase("After") == L"y", "Language: two backslashes do not continue the value");
    expect(phrase("Lone") == L"aqb" && phrase("Dup") == L"second" && phrase("Equals") == L"a=b=c", "Language: lone backslash, duplicate key, first equals sign");
    expect(phrase("Empty").empty() && phrase("") == L"nokey" && phrase(" leading") == L"v" && phrase("#Hash") == L"<none>", "Language: empty value, empty key, comment line");

    // Localize: the same answers for the keys of the map, with and without the '#', for a roomy and a tiny destination.
    std::vector<std::string> keys = {"Plain", "#Plain", "Cont", "Esc", "Bad", "Tail", "Missing", "#Missing", "#", "", "Dup"};
    size_t sampled = 0;
    for (const auto& entry : phrasesOf(stock)) {
        if (++sampled % 37 == 0) keys.push_back(entry.first);
    }
    size_t localizeMismatches = 0;
    for (const std::string& key : keys) {
        for (const int count : {1, 2, 5, 512}) {
            if (!(localizeWith(stock, key.c_str(), count) == localizeWith(ours, key.c_str(), count))) ++localizeMismatches;
            if (key.empty() || key[0] == '#') continue;
            const std::string tokenized = "#" + key;
            if (!(localizeWith(stock, tokenized.c_str(), count) == localizeWith(ours, tokenized.c_str(), count))) ++localizeMismatches;
        }
    }
    expectEqual(localizeMismatches, size_t{0}, "Language: Localize answers like the stock object (" + std::to_string(keys.size()) + " keys)");
    expect(!callSubsystem<bool>(ours, 3, static_cast<const char*>(nullptr), static_cast<wchar_t*>(nullptr), 0) &&
               !callSubsystem<bool>(stock, 3, static_cast<const char*>(nullptr), static_cast<wchar_t*>(nullptr), 0),
           "Language: a null key is not found");

    // SetLanguageByName: every Steam name, an unknown one, and the same name again (which does not load anything).
    for (const char* name : {"german", "french", "schinese", "portuguese", "koreana", "russian", "bogus", "english", "danish", "dutch", "finnish", "italian",
                             "norwegian", "polish", "tchinese", "spanish", "swedish", "thai", "japanese", "hungarian", "czech", "turkish", "bulgarian", "greek"}) {
        setByName(name);
        sameState(name);
    }
    setByName("german");
    setByName("german");
    sameState("the same name twice");

    // Reapply loads the files of the current language again.
    onBoth("Reapply", stock, ours, [&](void* object) { callSubsystem<void>(object, 2); });
    sameState("Reapply");
    expect(phrase("Plain") == L"Hello", "Language: Reapply keeps the English layer");

    // Slot 4 sets a console variable on the stock side; ours only reports a code it does not know.
    callSubsystem<void>(ours, 4);

    context.stockApi.callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "GAME");
    context.oursApi.callMain<bool>(slot::RemoveSearchPath, folder.string().c_str(), "GAME");
    std::error_code ignored;
    fs::remove_all(folder, ignored);
}
