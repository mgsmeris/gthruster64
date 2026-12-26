// The .vmt text parser: a port of KeyValues::ReadToken, LoadFromBuffer and RecursiveLoadFromBuffer
// (sdk2013/mp/src/tier1/KeyValues.cpp, the code the stock engine links) onto VmtDoc's flat node array.
#include "vmt.h"
#include "diag.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace g64ms {

namespace {

// KeyValues.cpp KEYVALUES_TOKEN_SIZE: a token keeps at most this many bytes minus the terminator.
constexpr size_t kMaxTokenBytes = 4095;
// RecursiveLoadFromBuffer stops above this place on the key stack, which holds two entries for each open section.
constexpr int kMaxStackLevel = 100;

bool isSpace(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

char lowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c; }

bool containsIgnoreCase(std::string_view text, std::string_view needle) {
    if (needle.size() > text.size()) return false;
    for (size_t at = 0; at + needle.size() <= text.size(); ++at) {
        size_t i = 0;
        while (i < needle.size() && lowerAscii(text[at + i]) == lowerAscii(needle[i])) ++i;
        if (i == needle.size()) return true;
    }
    return false;
}

// KeyValues.cpp EvaluateConditional with the platform flags of the Windows client: IsPC and IsWindows are
// true; X360, OSX, Linux and POSIX are false. Any other tag evaluates to false.
bool evaluateConditional(std::string_view tag) {
    if (!tag.empty() && tag.front() == '[') tag.remove_prefix(1);
    const bool negate = !tag.empty() && tag.front() == '!';
    if (containsIgnoreCase(tag, "$X360")) return false != negate;
    if (containsIgnoreCase(tag, "$WIN32")) return true != negate;
    if (containsIgnoreCase(tag, "$WINDOWS")) return true != negate;
    if (containsIgnoreCase(tag, "$OSX")) return false != negate;
    if (containsIgnoreCase(tag, "$LINUX")) return false != negate;
    if (containsIgnoreCase(tag, "$POSIX")) return false != negate;
    return false;
}

// Characters a number can start with for strtol or the UCRT strtod (sign, digit, point, "inf", "nan", and
// leading white space, which both skip). Anything else is a string without calling either.
bool mayStartNumber(char c) {
    return isSpace(c) || c == '+' || c == '-' || c == '.' || (c >= '0' && c <= '9') || c == 'i' || c == 'I' ||
           c == 'n' || c == 'N';
}

}   // namespace

class VmtParser {
public:
    VmtParser(VmtDoc& doc, std::string_view text, const VmtParseOptions& options)
        : doc_(doc), p_(text.data()), end_(text.data() + text.size()), options_(options) {}

    void run() {
        for (;;) {
            Token key;
            if (!readToken(key) || key.text.empty()) break;

            if (equalsIgnoreCase(key.text, "#include") || equalsIgnoreCase(key.text, "#base")) {
                Token file;
                if (!readToken(file) || file.text.empty()) error(equalsIgnoreCase(key.text, "#base") ? "#base is NULL " : "#include is NULL ");
                ++doc_.unsupportedDirectives_;
                continue;
            }

            bool accepted = true;
            const uint32_t root = doc_.newNode(VmtDoc::kNone, key.text);
            Token open;
            if (!readToken(open)) open = Token{};
            if (open.conditional) {
                accepted = evaluateConditional(open.text);
                if (!readToken(open)) open = Token{};
            }
            if (open.text == "{" && !open.quoted) {
                parseSection(root);
            } else {
                error("LoadFromBuffer: missing {");
            }
            if (!accepted) doc_.unlinkLast(VmtDoc::kNone, root);
        }
    }

private:
    struct Token {
        std::string_view text;
        bool quoted = false;
        bool conditional = false;
    };

    static bool equalsIgnoreCase(std::string_view a, std::string_view b) { return VmtDoc::equalsIgnoreCase(a, b); }

    // KeyValues.cpp CKeyValuesErrorStack::ReportError: the message, then the keys the parser is in and, in "(*...*)", those it was in.
    void error(const char* message) {
        if (doc_.errorCount_++ == 0) doc_.firstError_ = message;
        if (options_.fileName.empty() || !options_.printErrors) return;
        Warn("KeyValues Error: %s in file %.*s\n", message, static_cast<int>(options_.fileName.size()), options_.fileName.data());
        bool any = false;
        for (int i = 0; i < (std::min)(stackMax_, kStackEntries); ++i) {
            const std::string_view key = stack_[i];
            if (key.empty()) continue;
            Warn(i < stackSize_ ? "%.*s, " : "(*%.*s*), ", static_cast<int>(key.size()), key.data());
            any = true;
        }
        if (any) Warn("\n");
    }

    // CKeyErrorContext: a place on the key stack for as long as it lives, without a name until one is set.
    class StackPlace {
    public:
        StackPlace(VmtParser& parser, std::string_view key) : parser_(parser), level_(parser.stackSize_++) {
            set(key);
            parser_.stackMax_ = (std::max)(parser_.stackMax_, level_);
        }
        ~StackPlace() { --parser_.stackSize_; }
        StackPlace(const StackPlace&) = delete;
        StackPlace& operator=(const StackPlace&) = delete;
        void set(std::string_view key) { if (level_ < kStackEntries) parser_.stack_[level_] = key; }
        int level() const { return level_; }

    private:
        VmtParser& parser_;
        int level_;
    };

    // Returns false at the end of the input (the stock function returns a null pointer).
    bool readToken(Token& token) {
        token = Token{};
        for (;;) {
            while (p_ < end_ && isSpace(*p_)) ++p_;
            if (p_ == end_) return false;
            if (p_ + 1 < end_ && p_[0] == '/' && p_[1] == '/') {
                while (p_ < end_ && *p_ != '\n') ++p_;
                continue;
            }
            break;
        }

        if (*p_ == '"') {
            token.quoted = true;
            readQuoted(token);
            return true;
        }
        if (*p_ == '{' || *p_ == '}') {
            token.text = std::string_view(p_, 1);
            ++p_;
            return true;
        }

        const char* start = p_;
        bool conditionalStart = false;
        while (p_ < end_ && *p_ != '\0' && *p_ != '"' && *p_ != '{' && *p_ != '}') {
            if (*p_ == '[') conditionalStart = true;
            if (*p_ == ']' && conditionalStart) token.conditional = true;
            if (isSpace(*p_)) break;
            ++p_;
        }
        size_t length = static_cast<size_t>(p_ - start);
        if (length > kMaxTokenBytes) {
            error(" ReadToken overflow");
            length = kMaxTokenBytes;
        }
        token.text = std::string_view(start, length);
        return true;
    }

    void readQuoted(Token& token) {
        ++p_;   // opening quote
        if (!options_.escapeSequences) {
            const char* close = static_cast<const char*>(std::memchr(p_, '"', static_cast<size_t>(end_ - p_)));
            const char* stop = close ? close : end_;
            size_t length = static_cast<size_t>(stop - p_);
            token.text = std::string_view(p_, length > kMaxTokenBytes ? kMaxTokenBytes : length);
            p_ = close ? close + 1 : end_;
            return;
        }

        std::string decoded;
        while (p_ < end_ && *p_ != '"') {
            char c = *p_++;
            if (c == '\\' && p_ < end_) {
                const char replacement = escapeReplacement(*p_);
                if (replacement) {
                    c = replacement;
                    ++p_;
                }
            }
            if (decoded.size() < kMaxTokenBytes) decoded.push_back(c);
        }
        if (p_ < end_) ++p_;   // closing quote
        token.text = doc_.keep(decoded);
    }

    // The C string conversions of tier1/characterset.cpp GetCStringCharConversion; 0 when `c` is not one.
    static char escapeReplacement(char c) {
        switch (c) {
            case 'n': return '\n';
            case 't': return '\t';
            case 'v': return '\v';
            case 'b': return '\b';
            case 'r': return '\r';
            case 'f': return '\f';
            case 'a': return '\a';
            case '\\': return '\\';
            case '?': return '?';
            case '\'': return '\'';
            case '"': return '"';
            default: return 0;
        }
    }

    // RecursiveLoadFromBuffer for the block whose "{" has just been read.
    void parseSection(uint32_t section) {
        const StackPlace own(*this, doc_.nodes_[section].key);
        if (own.level() > kMaxStackLevel) {
            error("RecursiveLoadFromBuffer:  recursion overflow");
            return;
        }
        StackPlace current(*this, {});
        for (;;) {
            bool accepted = true;

            Token name;
            if (!readToken(name)) {
                error("RecursiveLoadFromBuffer:  got EOF instead of keyname");
                return;
            }
            if (name.text.empty()) {
                error("RecursiveLoadFromBuffer:  got empty keyname");
                return;
            }
            if (name.text == "}" && !name.quoted) return;

            const uint32_t node = doc_.newNode(section, name.text);
            current.set(name.text);

            Token value;
            bool haveValue = readToken(value);
            if (haveValue && value.conditional) {
                accepted = evaluateConditional(value.text);
                haveValue = readToken(value);
            }
            if (!haveValue) {
                error("RecursiveLoadFromBuffer:  got NULL key");
                return;
            }
            if (value.text == "}" && !value.quoted) {
                error("RecursiveLoadFromBuffer:  got } in key");
                return;
            }

            if (value.text == "{" && !value.quoted) {
                current.set({});
                parseSection(node);
            } else {
                if (value.conditional) {
                    error("RecursiveLoadFromBuffer:  got conditional between key and value");
                    return;
                }
                classify(doc_.nodes_[node], value.text);

                // A conditional tag may follow the value; anything else is put back.
                const char* resume = p_;
                Token peek;
                if (readToken(peek) && peek.conditional) {
                    accepted = evaluateConditional(peek.text);
                } else {
                    p_ = resume;
                }
            }

            if (!accepted) doc_.unlinkLast(section, node);
        }
    }

    // The value typing of RecursiveLoadFromBuffer: uint64 for "0x" plus 16 digits, float when strtod consumes
    // more than strtol and the whole token, int when strtol consumes the whole token, otherwise string.
    static void classify(VmtNode& node, std::string_view value) {
        node.text = value;
        node.type = VmtType::String;
        if (value.empty()) return;

        if (value.size() == 18 && value[0] == '0' && value[1] == 'x') {
            uint64_t result = 0;
            for (size_t i = 2; i < 18; ++i) {
                char digit = value[i];
                if (digit >= 'a') digit = static_cast<char>(digit - ('a' - ('9' + 1)));
                else if (digit >= 'A') digit = static_cast<char>(digit - ('A' - ('9' + 1)));
                result = result * 16 + static_cast<uint64_t>(static_cast<int64_t>(digit - '0'));
            }
            node.type = VmtType::UInt64;
            node.uint64Value = result;
            return;
        }
        if (!mayStartNumber(value[0])) return;

        char buffer[kMaxTokenBytes + 1];
        std::memcpy(buffer, value.data(), value.size());
        buffer[value.size()] = '\0';
        char* intEnd;
        char* floatEnd;
        const char* tokenEnd = buffer + value.size();
        // The stock code reads errno after the calls without clearing it; a stale ERANGE would turn "2147483647"
        // into a string. We start from a clean errno so the result does not depend on earlier calls.
        errno = 0;
        const long integer = std::strtol(buffer, &intEnd, 10);
        const bool overflow = (integer == LONG_MAX || integer == LONG_MIN) && errno == ERANGE;
        const float real = static_cast<float>(std::strtod(buffer, &floatEnd));

        if (floatEnd > intEnd && floatEnd == tokenEnd) {
            node.type = VmtType::Float;
            node.floatValue = real;
        } else if (intEnd == tokenEnd && !overflow) {
            node.type = VmtType::Int;
            node.intValue = static_cast<int32_t>(integer);
        }
    }

    VmtDoc& doc_;
    const char* p_;
    const char* end_;
    VmtParseOptions options_;
    static constexpr int kStackEntries = 64;
    std::string_view stack_[kStackEntries];
    int stackSize_ = 0;
    int stackMax_ = 0;
};

bool VmtDoc::equalsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (lowerAscii(a[i]) != lowerAscii(b[i])) return false;
    }
    return true;
}

void VmtDoc::clear() {
    nodes_.clear();
    strings_.clear();
    owned_.clear();
    firstRoot_ = lastRoot_ = kNone;
    errorCount_ = 0;
    unsupportedDirectives_ = 0;
    firstError_.clear();
}

void VmtDoc::parse(std::string_view text, const VmtParseOptions& options) {
    clear();
    VmtParser(*this, text, options).run();
}

void VmtDoc::parseOwned(std::vector<char> bytes, const VmtParseOptions& options) {
    clear();
    owned_ = std::move(bytes);
    VmtParser(*this, std::string_view(owned_.data(), owned_.size()), options).run();
}

std::string_view VmtDoc::keep(std::string_view text) {
    strings_.emplace_back(text);
    return strings_.back();
}

uint32_t VmtDoc::newNode(uint32_t parent, std::string_view key) {
    VmtNode node{};
    node.key = key;
    node.parent = parent;
    node.firstChild = node.lastChild = node.next = kNone;
    node.type = VmtType::Section;
    const uint32_t index = static_cast<uint32_t>(nodes_.size());
    nodes_.push_back(node);

    uint32_t& first = parent == kNone ? firstRoot_ : nodes_[parent].firstChild;
    uint32_t& last = parent == kNone ? lastRoot_ : nodes_[parent].lastChild;
    if (first == kNone) {
        first = index;
    } else {
        nodes_[last].next = index;
    }
    last = index;
    return index;
}

void VmtDoc::unlinkLast(uint32_t parent, uint32_t node) {
    uint32_t& first = parent == kNone ? firstRoot_ : nodes_[parent].firstChild;
    uint32_t& last = parent == kNone ? lastRoot_ : nodes_[parent].lastChild;
    if (first == node) {
        first = last = kNone;
        return;
    }
    uint32_t before = first;
    while (nodes_[before].next != node) before = nodes_[before].next;
    nodes_[before].next = kNone;
    last = before;
}

uint32_t VmtDoc::find(uint32_t parent, std::string_view key) const {
    uint32_t child = parent == kNone ? firstRoot_ : nodes_[parent].firstChild;
    while (child != kNone && !equalsIgnoreCase(nodes_[child].key, key)) child = nodes_[child].next;
    return child;
}

bool VmtDoc::anyKeyContains(std::string_view part) const {
    return std::any_of(nodes_.begin(), nodes_.end(), [&](const VmtNode& node) { return containsIgnoreCase(node.key, part); });
}

size_t VmtDoc::liveNodeCount() const {
    size_t count = 0;
    std::vector<uint32_t> pending;
    for (uint32_t root = firstRoot_; root != kNone; root = nodes_[root].next) pending.push_back(root);
    while (!pending.empty()) {
        const uint32_t index = pending.back();
        pending.pop_back();
        ++count;
        for (uint32_t child = nodes_[index].firstChild; child != kNone; child = nodes_[child].next) pending.push_back(child);
    }
    return count;
}

uint32_t VmtDoc::findKey(uint32_t parent, std::string_view key, bool create) {
    const uint32_t found = find(parent, key);
    if (found != kNone || !create) return found;
    return newNode(parent, keep(key));
}

uint32_t VmtDoc::scalarSlot(uint32_t parent, std::string_view key) { return findKey(parent, key, true); }

void VmtDoc::setString(uint32_t parent, std::string_view key, std::string_view value) {
    VmtNode& node = nodes_[scalarSlot(parent, key)];
    node.type = VmtType::String;
    node.text = keep(value);
}

void VmtDoc::setInt(uint32_t parent, std::string_view key, int32_t value) {
    VmtNode& node = nodes_[scalarSlot(parent, key)];
    node.type = VmtType::Int;
    node.intValue = value;
    node.text = {};
}

void VmtDoc::setFloat(uint32_t parent, std::string_view key, float value) {
    VmtNode& node = nodes_[scalarSlot(parent, key)];
    node.type = VmtType::Float;
    node.floatValue = value;
    node.text = {};
}

uint32_t VmtDoc::appendSection(uint32_t parent, std::string_view key) { return newNode(parent, keep(key)); }

void VmtDoc::appendString(uint32_t parent, std::string_view key, std::string_view value) {
    VmtNode& node = nodes_[newNode(parent, keep(key))];
    node.type = VmtType::String;
    node.text = keep(value);
}

void VmtDoc::appendInt(uint32_t parent, std::string_view key, int32_t value) {
    VmtNode& node = nodes_[newNode(parent, keep(key))];
    node.type = VmtType::Int;
    node.intValue = value;
}

void VmtDoc::appendFloat(uint32_t parent, std::string_view key, float value) {
    VmtNode& node = nodes_[newNode(parent, keep(key))];
    node.type = VmtType::Float;
    node.floatValue = value;
}

void VmtDoc::appendUInt64(uint32_t parent, std::string_view key, uint64_t value) {
    VmtNode& node = nodes_[newNode(parent, keep(key))];
    node.type = VmtType::UInt64;
    node.uint64Value = value;
}

}   // namespace g64ms
