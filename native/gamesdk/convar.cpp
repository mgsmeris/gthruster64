#include "convar.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <xmmintrin.h>

namespace g64sdk {

// The sizes and offsets engine.dll depends on. The stock constructors store to exactly these.
struct ConVarLayoutCheck {
    static_assert(sizeof(ConCommandBase) == 0x30);
    static_assert(sizeof(ConCommand) == 0x48);
    static_assert(sizeof(ConVar) == 0x80);
    static_assert(offsetof(ConVar, parent_) == 0x38);
    static_assert(offsetof(ConVar, defaultValue_) == 0x40);
    static_assert(offsetof(ConVar, string_) == 0x48);
    static_assert(offsetof(ConVar, stringLength_) == 0x50);
    static_assert(offsetof(ConVar, floatValue_) == 0x54);
    static_assert(offsetof(ConVar, intValue_) == 0x58);
    static_assert(offsetof(ConVar, hasMin_) == 0x5C);
    static_assert(offsetof(ConVar, minValue_) == 0x60);
    static_assert(offsetof(ConVar, hasMax_) == 0x64);
    static_assert(offsetof(ConVar, maxValue_) == 0x68);
    static_assert(offsetof(ConVar, changeCallback_) == 0x70);
    static_assert(offsetof(ConVar, overrideString_) == 0x78);
};

namespace {

// Printed form of a float value, as the engine's "%f" gives it.
constexpr size_t kNumberTextBytes = 32;

char* copyString(const char* text, int& lengthWithTerminator) {
    lengthWithTerminator = static_cast<int>(std::strlen(text)) + 1;
    char* copy = new char[lengthWithTerminator];
    std::memcpy(copy, text, lengthWithTerminator);
    return copy;
}

}   // namespace

void ConCommandBase::CreateBase(const char* name, const char* help, int flags) {
    registered_ = false;
    name_ = name;
    help_ = help ? help : "";
    flags_ = flags;
}

ConCommand::ConCommand(const char* name, ICommandCallback* callback, const char* help, int flags) : callback_(callback) {
    CreateBase(name, help, flags);
}

int ConCommand::AutoCompleteSuggest(const char*, void*) {
    return 0;
}

void ConCommand::Dispatch(const CCommandLayout& command) {
    if ((kind_ & kCallbackInterface) && callback_) static_cast<ICommandCallback*>(callback_)->CommandCallback(command);
}

ConVar::ConVar(const Spec& spec) {
    Create(spec);
}

ConVar::~ConVar() {
    delete[] string_;
    delete[] overrideString_;
}

void ConVar::Create(const Spec& spec) {
    parent_ = this;
    defaultValue_ = spec.defaultValue ? spec.defaultValue : "";
    string_ = copyString(defaultValue_, stringLength_);
    hasMin_ = spec.hasMin;
    minValue_ = spec.min;
    hasMax_ = spec.hasMax;
    maxValue_ = spec.max;
    changeCallback_ = spec.changeCallback;
    floatValue_ = static_cast<float>(std::atof(string_));
    intValue_ = std::atoi(string_);
    CreateBase(spec.name, spec.help, spec.flags);
}

void ConVar::SetOverrideString(const char* value) {
    ConVar* root = parent_;
    delete[] root->overrideString_;
    int ignored = 0;
    root->overrideString_ = copyString(value ? value : "", ignored);
}

int ConVar::effectiveInt() const {
    const ConVar* root = parent_;
    if (root->overrideString_ && *root->overrideString_) return std::atoi(root->overrideString_);
    return root->intValue_;
}

bool ConVar::ClampValue(float& value) {
    if (hasMin_ && value < minValue_) {
        value = minValue_;
        return true;
    }
    if (hasMax_ && value > maxValue_) {
        value = maxValue_;
        return true;
    }
    return false;
}

// The engine's float to int conversion (cvttss2si): values outside the int range and NaN give INT_MIN. A plain cast
// of such a value is undefined behaviour.
static int truncateToInt(float value) {
    return _mm_cvtt_ss2si(_mm_set_ss(value));
}

// The text the engine stores for a number it computed (a clamped string, a float): a whole number prints as an integer,
// anything else with "%f". Read from the x64 setters (datacache.dll 1BE15-1BE94: floor through a 64-bit truncation, which
// leaves values past 2^63 and NaN as they are, so those print with "%d" too); the SDK always prints "%f".
static void formatNumber(char* text, size_t size, float value) {
    constexpr double kBeyondInt64 = 9223372036854775808.0;   // 2^63: cvttsd2si saturates, the engine keeps the value as its floor
    const double wide = value;
    const bool whole = std::isnan(wide) || std::fabs(wide) >= kBeyondInt64 || wide == std::floor(wide);
    if (whole) std::snprintf(text, size, "%d", truncateToInt(value));
    else std::snprintf(text, size, "%f", wide);
}

// Material-thread variables are only set from the material thread; from any other thread the engine queues
// the change. Same test in all three setters.
#define G64_QUEUE_IF_NOT_ALLOWED(value)                                                      \
    if (IsFlagSet(FCVAR_MATERIAL_THREAD_MASK) && cvar_ && !cvar_->IsMaterialThreadSetAllowed()) { \
        cvar_->QueueMaterialThreadSetValue(this, value);                                     \
        return;                                                                              \
    }

void ConVar::InternalSetValue(const char* value) {
    G64_QUEUE_IF_NOT_ALLOWED(value)

    const float oldValue = floatValue_;
    float newValue = value ? static_cast<float>(std::atof(value)) : 0.0f;
    char clamped[kNumberTextBytes];
    const char* text = value;
    if (ClampValue(newValue)) {
        formatNumber(clamped, sizeof(clamped), newValue);
        text = clamped;
    }
    floatValue_ = newValue;
    intValue_ = truncateToInt(newValue);
    if (!(flags_ & FCVAR_NEVER_AS_STRING)) ChangeStringValue(text, oldValue);
}

void ConVar::InternalSetFloatValue(float value) {
    if (value == floatValue_) return;
    G64_QUEUE_IF_NOT_ALLOWED(value)

    ClampValue(value);
    const float oldValue = floatValue_;
    floatValue_ = value;
    intValue_ = truncateToInt(value);
    if (flags_ & FCVAR_NEVER_AS_STRING) return;
    char text[kNumberTextBytes];
    formatNumber(text, sizeof(text), floatValue_);
    ChangeStringValue(text, oldValue);
}

void ConVar::InternalSetIntValue(int value) {
    if (value == intValue_) return;
    G64_QUEUE_IF_NOT_ALLOWED(value)

    float asFloat = static_cast<float>(value);
    if (ClampValue(asFloat)) value = truncateToInt(asFloat);
    const float oldValue = floatValue_;
    floatValue_ = asFloat;
    intValue_ = value;
    if (flags_ & FCVAR_NEVER_AS_STRING) return;
    char text[kNumberTextBytes];
    std::snprintf(text, sizeof(text), "%d", intValue_);
    ChangeStringValue(text, oldValue);
}

#undef G64_QUEUE_IF_NOT_ALLOWED

void ConVar::ChangeStringValue(const char* newValue, float oldFloatValue) {
    const std::string oldString(string_);
    if (newValue) {
        const int length = static_cast<int>(std::strlen(newValue)) + 1;
        if (length > stringLength_) {
            delete[] string_;
            string_ = new char[length];
            stringLength_ = length;
        }
        std::memcpy(string_, newValue, length);
    } else {
        *string_ = '\0';
    }

    // The callbacks run only when the text really changed.
    if (oldString == string_) return;
    if (changeCallback_) changeCallback_(this, oldString.c_str(), oldFloatValue);
    if (cvar_) cvar_->CallGlobalChangeCallbacks(this, oldString.c_str(), oldFloatValue);
}

}   // namespace g64sdk
