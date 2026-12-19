// ConCommandBase, ConCommand and ConVar with the x64 layout engine.dll reads (verified against the stock
// materialsystem.dll's constructors, 2026-12; asserted below):
//
//   ConCommandBase  +0x00 vptr, +0x08 next, +0x10 registered, +0x18 name, +0x20 help, +0x28 flags      (0x30)
//   ConCommand      +0x30 callback, +0x38 completion callback, +0x40 kind bits                         (0x48)
//   ConVar          +0x30 IConVar vptr, +0x38 parent, +0x40 default, +0x48 string, +0x50 length,
//                   +0x54 float, +0x58 int, +0x5C hasMin, +0x60 min, +0x64 hasMax, +0x68 max,
//                   +0x70 change callback, +0x78 override string                                       (0x80)
//
// The behaviour is the SDK's tier1/convar.cpp. The one addition is GMod's: ConVar has an override string at
// +0x78 (an 8-byte CUtlString in the stock object) and two extra virtual slots after the SDK's, 16 (set it)
// and 17 (read the flags). Where the override string is non-empty the stock code reads the integer value from
// it instead of m_nValue; effectiveInt() does the same.
#pragma once
#include <cstddef>
#include <cstdint>

#include "console_interface.h"

namespace g64sdk {

class ConCommandBase {
public:
    virtual ~ConCommandBase() = default;                                              // 0
    virtual bool IsCommand() const { return true; }                                   // 1
    virtual bool IsFlagSet(int flag) const { return (flags_ & flag) != 0; }           // 2
    virtual void AddFlags(int flags) { flags_ |= flags; }                             // 3
    virtual const char* GetName() const { return name_; }                             // 4
    virtual const char* GetHelpText() const { return help_; }                         // 5
    virtual bool IsRegistered() const { return registered_; }                         // 6
    virtual CVarDLLIdentifier GetDLLIdentifier() const { return dllIdentifier_; }     // 7
    virtual void CreateBase(const char* name, const char* help, int flags);           // 8
    // Registration with the engine is done by ConsoleRegistry, not by each object (the stock constructors
    // register through a static list; this DLL has one owner of all its console objects).
    virtual void Init() {}                                                            // 9

    ConCommandBase* next() const { return next_; }
    static void setDllIdentifier(CVarDLLIdentifier id) { dllIdentifier_ = id; }

protected:
    ConCommandBase() = default;

    ConCommandBase* next_ = nullptr;     // +0x08, written by the engine's RegisterConCommand
    bool registered_ = false;            // +0x10
    const char* name_ = "";              // +0x18
    const char* help_ = "";              // +0x20
    int flags_ = 0;                      // +0x28

    static inline CVarDLLIdentifier dllIdentifier_ = 0;
};

class ConCommand : public ConCommandBase {
public:
    ConCommand(const char* name, ICommandCallback* callback, const char* help, int flags);
    ~ConCommand() override = default;

    bool IsCommand() const override { return true; }                                   // 1
    virtual int AutoCompleteSuggest(const char* partial, void* suggestions);            // 10
    virtual bool CanAutoComplete() { return (kind_ & kHasCompletion) != 0; }            // 11
    virtual void Dispatch(const CCommandLayout& command);                               // 12

private:
    static constexpr uint8_t kHasCompletion = 1;
    static constexpr uint8_t kNewStyleCallback = 2;
    static constexpr uint8_t kCallbackInterface = 4;

    void* callback_ = nullptr;           // +0x30 ICommandCallback* (this DLL registers only those)
    void* completion_ = nullptr;         // +0x38
    uint8_t kind_ = kCallbackInterface;  // +0x40
};

class ConVar : public ConCommandBase, public IConVar {
public:
    struct Spec {
        const char* name;
        const char* defaultValue;
        int flags = 0;
        const char* help = nullptr;
        bool hasMin = false;
        float min = 0.0f;
        bool hasMax = false;
        float max = 0.0f;
        FnChangeCallback changeCallback = nullptr;
    };

    explicit ConVar(const Spec& spec);
    ~ConVar() override;
    ConVar(const ConVar&) = delete;
    ConVar& operator=(const ConVar&) = delete;

    // The ICvar every ConVar of this DLL calls for material-thread queuing and the global change callbacks.
    static void setCvar(ICvar* cvar) { cvar_ = cvar; }

    // ---- ConCommandBase slots with the ConVar twist (they read the parent, which is this object)
    bool IsCommand() const override { return false; }                                  // 1
    bool IsFlagSet(int flag) const override { return (parent_->flags_ & flag) != 0; }  // 2
    void AddFlags(int flags) override { parent_->flags_ |= flags; }                    // 3
    const char* GetName() const override { return parent_->name_; }                    // 4
    const char* GetHelpText() const override { return parent_->help_; }                // 5
    bool IsRegistered() const override { return parent_->registered_; }                // 6

    // ---- ConVar's own slots, 10-17
    virtual void InternalSetValue(const char* value);                                  // 10
    virtual void InternalSetFloatValue(float value);                                   // 11
    virtual void InternalSetIntValue(int value);                                       // 12
    virtual bool ClampValue(float& value);                                             // 13
    virtual void ChangeStringValue(const char* newValue, float oldFloatValue);         // 14
    virtual void Create(const Spec& spec);                                             // 15
    virtual void SetOverrideString(const char* value);                                 // 16
    virtual int GetFlags() const { return parent_->flags_; }                           // 17

    // ---- IConVar (the sub-object at +0x30)
    void SetValue(const char* value) override { parent_->InternalSetValue(value); }
    void SetValue(float value) override { parent_->InternalSetFloatValue(value); }
    void SetValue(int value) override { parent_->InternalSetIntValue(value); }

    const char* getString() const { return parent_->string_; }
    float getFloat() const { return parent_->floatValue_; }
    int getInt() const { return parent_->intValue_; }
    // The integer the DLL's own code reads: the override string when there is one, else the value.
    int effectiveInt() const;
    const char* defaultValue() const { return parent_->defaultValue_; }

private:
    ConVar* parent_ = this;              // +0x38
    const char* defaultValue_ = "";      // +0x40
    char* string_ = nullptr;             // +0x48
    int stringLength_ = 0;               // +0x50
    float floatValue_ = 0.0f;            // +0x54
    int intValue_ = 0;                   // +0x58
    bool hasMin_ = false;                // +0x5C
    float minValue_ = 0.0f;              // +0x60
    bool hasMax_ = false;                // +0x64
    float maxValue_ = 0.0f;              // +0x68
    FnChangeCallback changeCallback_ = nullptr;   // +0x70
    char* overrideString_ = nullptr;     // +0x78

    static inline ICvar* cvar_ = nullptr;

    // Offsets are checked in convar.cpp, where the class is complete.
    friend struct ConVarLayoutCheck;
};

}   // namespace g64sdk
