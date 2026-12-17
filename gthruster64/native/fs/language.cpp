// The language object (Language::FileSystem, stock vtable B0E48, 5 slots, object at the stock file system + 0x688). It keeps the
// phrases of resource/localization/<code>/*.properties as a map from key to wide string and answers Localize from it.
// docs/fs-rewrite.md ("Gamemode, LegacyAddons and Language") lists the stock RVA of every slot and what is left out.
#include "language.h"

#include "subsystem_objects.h"

#include "file.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

extern "C" {
__declspec(dllimport) void Msg(const char* format, ...);
__declspec(dllimport) void Warning(const char* format, ...);
}
__declspec(dllimport) void DevMsg(const char* format, ...);

namespace g64fs {
namespace {

constexpr const char* kPathId = "GAME";
constexpr std::string_view kLocalizationFolder = "resource/localization/";
constexpr std::string_view kFallbackCode = "en";
constexpr const char* kPropertiesPattern = "*.properties";
constexpr size_t kMinimumCodeLength = 2;      // shorter codes are not a language the stock object reapplies
constexpr size_t kLineCharacters = 0x1000;     // wide characters the stock line conversion has room for
constexpr size_t kReadChunk = 16 * 1024;

// The Steam language names the game launches with, and the codes of the localization folders.
struct LanguageName {
    const char* name;
    const char* code;
};
constexpr LanguageName kLanguages[] = {
    {"english", "en"},    {"danish", "da"},    {"dutch", "nl"},     {"finnish", "fi"},    {"french", "fr"},     {"german", "de"},
    {"italian", "it"},    {"koreana", "ko"},   {"norwegian", "no"}, {"polish", "pl"},     {"portuguese", "pt-PT"}, {"russian", "ru"},
    {"schinese", "zh-CN"}, {"tchinese", "zh-TW"}, {"spanish", "es-ES"}, {"swedish", "sv-SE"}, {"thai", "th"},      {"japanese", "ja"},
    {"hungarian", "hu"},  {"czech", "cs"},     {"turkish", "tr"},   {"bulgarian", "bg"},  {"greek", "el"},
};

// The stock layout: the vtable, the phrase map (an MSVC std::map is the head node pointer and the count), the current code and two
// strings the stock object initialises and never uses.
struct LanguageObject {
    void** vtable;
    std::map<std::string, std::wstring> phrases;
    std::string code;
    std::string reserved38;
    std::string reserved58;
};
static_assert(sizeof(std::map<std::string, std::wstring>) == 16, "the stock map is the head pointer and the count");
static_assert(offsetof(LanguageObject, phrases) == 0x08 && offsetof(LanguageObject, code) == 0x18, "stock layout");
static_assert(offsetof(LanguageObject, reserved38) == 0x38 && offsetof(LanguageObject, reserved58) == 0x58, "stock layout");

FileSystem* g_files = nullptr;
LanguageObject g_object;

const char* codeForName(const char* name) {
    for (const LanguageName& language : kLanguages)
        if (std::strcmp(language.name, name) == 0) return language.code;
    return kFallbackCode.data();
}

const char* nameForCode(const std::string& code) {
    for (const LanguageName& language : kLanguages)
        if (code == language.code) return language.name;
    return nullptr;
}

// A value ends in a continuation when it has an odd number of backslashes at its end.
bool continuesOnNextLine(std::string_view text) {
    size_t backslashes = 0;
    while (backslashes < text.size() && text[text.size() - 1 - backslashes] == '\\') ++backslashes;
    return (backslashes & 1) != 0;
}

// The value of a phrase as UTF-16: "\uXXXX" is one code unit, "\n" a line feed, any other backslash is dropped (the character after
// it is looked at on its own, so "\\n" is a line feed too). A bad hex digit prints a message and leaves the digit's raw value in.
std::wstring unescape(std::string_view text) {
    wchar_t wide[kLineCharacters] = {};
    if (!text.empty()) MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide, static_cast<int>(kLineCharacters - 1));
    const std::wstring_view source(wide);
    const auto at = [&](size_t index) { return index < source.size() ? source[index] : L'\0'; };

    std::wstring result;
    size_t index = 0;
    while (index < source.size()) {
        const wchar_t character = source[index];
        if (character == L'\\' && at(index + 1) == L'u') {
            unsigned value = 0;
            for (size_t digit = 0; digit < 4; ++digit) {
                const wchar_t hex = at(index + 2 + digit);
                value = (value << 4) + hex;
                if (hex >= L'0' && hex <= L'9') value -= L'0';
                else if (hex >= L'A' && hex <= L'F') value -= L'A' - 10;
                else if (hex >= L'a' && hex <= L'f') value -= L'a' - 10;
                else Msg("Error pasring localization string..\n");
            }
            result.push_back(static_cast<wchar_t>(value));
            index += 6;
        } else if (character == L'\\' && at(index + 1) == L'n') {
            result.push_back(L'\n');
            index += 2;
        } else if (character == L'\\') {
            ++index;
        } else {
            result.push_back(character);
            ++index;
        }
    }
    return result;
}

// The lines of a .properties file: "key=value" sets a phrase, a value that ends in an odd number of backslashes goes on in the next
// line (without its leading tabs and spaces), '#' starts a comment line.
void parseProperties(LanguageObject& self, std::string_view text) {
    std::string lastKey;
    bool continued = false;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        start = end + 1;

        if (!line.empty() && line.front() == '#') continue;
        const size_t equals = line.find('=');
        if (equals != std::string_view::npos) {
            lastKey.assign(line.substr(0, equals));
            const std::string_view value = line.substr(equals + 1);
            continued = continuesOnNextLine(value);
            self.phrases[lastKey] = unescape(value);
        } else if (continued) {
            continued = continuesOnNextLine(line);
            const size_t first = line.find_first_not_of("\t ");
            line.remove_prefix(first == std::string_view::npos ? line.size() : first);
            self.phrases[lastKey] += unescape(line);
        }
    }
}

bool loadProperties(LanguageObject& self, const std::string& path) {
    const std::unique_ptr<FileObject> file = g_files->open(path.c_str(), "rt", kPathId);
    if (!file) {
        Warning("Failed to read language file %s\n", path.c_str());
        return false;
    }
    std::string text;
    char chunk[kReadChunk];
    for (int length = file->read(chunk, sizeof chunk); length > 0; length = file->read(chunk, sizeof chunk)) text.append(chunk, static_cast<size_t>(length));
    // The stock object reads the file into a text buffer and uses it as a C string.
    text.resize(std::strlen(text.c_str()));
    parseProperties(self, text);
    return true;
}

// The .properties files of one language folder, as "resource/localization/<code>/<file>".
void listProperties(std::string_view code, std::vector<std::string>& files) {
    std::string directory(kLocalizationFolder);
    directory.append(code);
    directory += '/';
    FindHandle handle = kInvalidFindHandle;
    for (const char* name = g_files->findFirst(directory + kPropertiesPattern, kPathId, handle); name; name = g_files->findNext(handle)) files.push_back(directory + name);
    g_files->findClose(handle);
}

// Slot 0 (A2C0): English is the base that every other language lays over. The stock slot also stores the code in the gmod_language
// console variable when that holds fewer than two characters, and runs the LanguageChanged hook on a change that is not forced.
void setLanguage(LanguageObject* self, const char* code, bool force) {
    if (!force && self->code == code) return;
    self->code = code;

    std::vector<std::string> files;
    listProperties(kFallbackCode, files);
    if (self->code != kFallbackCode) listProperties(self->code, files);
    if (files.empty()) return;

    self->phrases.clear();
    for (const std::string& file : files) loadProperties(*self, file);
}

// Slot 1 (AF80): a Steam language name; an unknown or missing name is English.
void setLanguageByName(LanguageObject* self, const char* name) { setLanguage(self, name ? codeForName(name) : kFallbackCode.data(), false); }

// Slot 2 (C760).
void reapply(LanguageObject* self) {
    if (self->code.size() < kMinimumCodeLength) return;
    const std::string code = self->code;
    setLanguage(self, code.c_str(), true);
}

// Slot 3 (B4C0): a key may carry the '#' of a localization token. The destination is cleared and filled up to `count - 1` characters.
bool localize(LanguageObject* self, const char* key, wchar_t* out, int count) {
    if (!key) return false;
    auto found = self->phrases.find(key);
    if (found == self->phrases.end()) {
        if (key[0] != '#') return false;
        found = self->phrases.find(key + 1);
        if (found == self->phrases.end()) return false;
    }
    if (count <= 0) return true;
    const size_t capacity = static_cast<size_t>(count);
    std::wmemset(out, L'\0', capacity);
    std::wmemcpy(out, found->second.data(), std::min(capacity - 1, found->second.size()));
    return true;
}

// Slot 4 (C780): the Source engine name of the current code, for the cl_language console variable. The variable itself is not set
// here (docs/fs-rewrite.md), so only the message of an unknown code remains.
void setEngineLanguage(LanguageObject* self) {
    if (!nameForCode(self->code)) DevMsg("[Language] Cannot find Source Engine language for '%s'\n", self->code.c_str());
}

}   // namespace

void reapplyLanguage() { reapply(&g_object); }

void* createLanguageObject(FileSystem& files, void** table) {
    g_files = &files;
    table[0] = reinterpret_cast<void*>(&setLanguage);
    table[1] = reinterpret_cast<void*>(&setLanguageByName);
    table[2] = reinterpret_cast<void*>(&reapply);
    table[3] = reinterpret_cast<void*>(&localize);
    table[4] = reinterpret_cast<void*>(&setEngineLanguage);
    g_object.vtable = table;
    return &g_object;
}

}   // namespace g64fs
