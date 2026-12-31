// Prediction's copies of the local player and its weapons. Every tick and every packet client.dll saves an entity's predicted fields
// to a buffer or restores them from one, by CPredictionCopy::TransferData (2BC7A0). It walks the tables of field descriptions from
// the entity's own class to the base class (2BAB20) and reads one description of 58h bytes for each field, most of them to copy four
// bytes.
//
// The tables do not change once the packed offsets are worked out, so the first copy of a table, in one direction and with one choice
// of fields, writes down what the walk does: the runs of bytes, neighbours joined, in the order of the walk. Later copies run that
// list.
//
// Which fields a walk leaves out: a field that a derived class describes again is marked in the base class's description (+50h) with
// the number of the walk, when the walk comes by the derived one, and passed over when it carries that number. The list leaves such
// fields out and writes the same marks. Strings are copied to their end as the shipped code does. The object with the script's
// variables (type 30) goes to the shipped walk, one field at a time and at its place in the order.
//
// The shipped function does everything else: comparing, reporting, a watched entity, a table seen for the first time, and a table
// with another table behind a pointer or with a kind of field it warns about. Only the game thread copies predicted fields.
#pragma once
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "detour.h"

namespace predictioncopy
{
using enginepatch::At;
using enginepatch::FunctionSite;

constexpr FunctionSite TransferSite = { 0x2BC7A0, 0x16A, 0x24cd17a8de577228ull };
constexpr size_t TransferMoved = 5;   // mov [rsp+8],rbx
constexpr FunctionSite WalkFieldsSite = { 0x2BAB20, 0x1628, 0x3c6fb672cb13f2a8ull };
constexpr FunctionSite WalkBasesSite = { 0x2BC910, 0x60, 0x56cda72defe2bc8bull };   // the same for each base class
constexpr size_t RvaWalkNumber = 0x88A1C8;
constexpr size_t RvaWatchedEntity = 0xA33648, VariableText = 0x78, VariableInteger = 0x58;   // a console variable (pwatchent)

struct TypeDescription;

struct FieldTable   // datamap_t
{
    TypeDescription* fields;
    int count;
    const char* className;
    FieldTable* base;
    bool chainsValidated, packedOffsetsComputed;
    int packedSize;
};
static_assert(offsetof(FieldTable, base) == 0x18 && offsetof(FieldTable, chainsValidated) == 0x20 && offsetof(FieldTable, packedSize) == 0x24);

struct TypeDescription   // typedescription_t
{
    int type;
    const char* name;
    int offset[2];   // in the entity, in a packed buffer
    uint16_t elements;
    uint16_t flags;
    const char* externalName;
    void* operations;
    void* input;
    FieldTable* embedded;
    int bytes;
    TypeDescription* overridden;
    int overriddenIn;   // the number of the walk
    float tolerance;
};
static_assert(sizeof(TypeDescription) == 0x58 && offsetof(TypeDescription, elements) == 0x18 && offsetof(TypeDescription, embedded) == 0x38 &&
              offsetof(TypeDescription, overridden) == 0x48 && offsetof(TypeDescription, overriddenIn) == 0x50);

enum FieldFlag : uint16_t { BehindPointer = 1 << 6, Networked = 1 << 8, Private = 1 << 9 };
enum FieldType : int { String = 2, Embedded = 10, ScriptVariables = 30 };
enum FieldChoice : int { AllFields = 0, NotNetworkedOnly = 1, NetworkedOnly = 2 };

struct Copier   // CPredictionCopy
{
    int choice;
    char* target;
    const char* source;
    int targetLayout, sourceLayout;   // indexes of TypeDescription::offset
    bool compares, reports, describes;
    const TypeDescription* field;
    const char* className;
    const FieldTable* table;
    bool shouldReport, shouldDescribe;
    int differences;
    bool copies;
    void* onField;
    const TypeDescription* watched;
    const char* operation;
};
static_assert(offsetof(Copier, targetLayout) == 0x18 && offsetof(Copier, compares) == 0x20 && offsetof(Copier, field) == 0x28 &&
              offsetof(Copier, differences) == 0x44 && offsetof(Copier, copies) == 0x48 && offsetof(Copier, operation) == 0x60);

using TransferFn = int(Copier*, const char* operation, int entityIndex, FieldTable*);
using WalkFieldsFn = void(Copier*, int walk, const FieldTable*, TypeDescription*, int count);

struct Step
{
    enum class Kind { Bytes, Text, Mark, ShippedWalk };
    Kind kind;
    uint32_t target, source;    // offsets in the two sides
    uint32_t bytes;             // Bytes
    TypeDescription* field;     // Mark: the overridden one; ShippedWalk: the one to copy
};

struct CopyList
{
    std::vector<Step> steps;
    bool shippedOnly = false;   // a field behind a pointer, or one the walk would warn about
};

inline unsigned char* g_client;
inline TransferFn* g_shippedTransfer;
inline enginepatch::Detour g_patch;

// ---------------------------------------------------------------- writing a list

constexpr int NotCopied = 0, Unknown = -1;

// Bytes of one element of a type that is copied as it lies in memory.
inline int ElementBytes(int type)
{
    switch (type)
    {
    case 1: case 5: case 9: case 13: return 4;   // a number, an integer, a colour, an entity
    case 3: return 12;                           // a vector
    case 4: return 16;                           // a quaternion
    case 6: case 8: return 1;                    // a truth value, a character
    case 7: return 2;
    case 31: return 8;
    case 0: case 11: case 12: case 14: case 15: case 16: case 17: case 18: case 19: case 21: case 26: case 32: return NotCopied;
    default: return Unknown;
    }
}

class ListWriter
{
public:
    ListWriter(CopyList& list, int choice, int targetLayout, int sourceLayout) : list_(list), choice_(choice), targetLayout_(targetLayout), sourceLayout_(sourceLayout) {}

    void WriteChain(const FieldTable* table)
    {
        for (; table; table = table->base) Write(*table, 0, 0);
    }

private:
    bool IsChosen(const TypeDescription& field) const
    {
        if (field.type == Embedded) return true;
        if (field.flags & Private) return false;
        if (choice_ == NotNetworkedOnly) return !(field.flags & Networked);
        if (choice_ == NetworkedOnly) return (field.flags & Networked) != 0;
        return true;
    }
    bool IsMarked(const TypeDescription& field) const { return std::find(marked_.begin(), marked_.end(), &field) != marked_.end(); }

    void Write(const FieldTable& table, uint32_t target, uint32_t source)
    {
        for (int i = 0; i < table.count; i++)
        {
            TypeDescription& field = table.fields[i];
            if (field.overridden)
            {
                marked_.push_back(field.overridden);
                list_.steps.push_back({ Step::Kind::Mark, 0, 0, 0, field.overridden });
            }
            if (!IsMarked(field) && IsChosen(field)) WriteField(field, target, source);
        }
    }

    void WriteField(TypeDescription& field, uint32_t target, uint32_t source)
    {
        const uint32_t fieldTarget = target + field.offset[targetLayout_], fieldSource = source + field.offset[sourceLayout_];
        if (field.type == Embedded)
        {
            if (field.flags & BehindPointer) list_.shippedOnly = true;
            else Write(*field.embedded, fieldTarget, fieldSource);
            return;
        }
        if (field.type == ScriptVariables)
        {
            list_.steps.push_back({ Step::Kind::ShippedWalk, target, source, 0, &field });
            lastRun_ = None;
            return;
        }
        if (field.type == String)
        {
            list_.steps.push_back({ Step::Kind::Text, fieldTarget, fieldSource, 0, nullptr });
            lastRun_ = None;
            return;
        }
        const int elementBytes = ElementBytes(field.type);
        if (elementBytes == Unknown) list_.shippedOnly = true;
        else if (elementBytes != NotCopied) WriteBytes(fieldTarget, fieldSource, static_cast<uint32_t>(elementBytes) * field.elements);
    }

    // Marks between two runs do not keep them apart: only the shipped walk reads marks.
    void WriteBytes(uint32_t target, uint32_t source, uint32_t bytes)
    {
        if (!bytes) return;
        if (lastRun_ != None)
        {
            Step& last = list_.steps[lastRun_];
            if (last.target + last.bytes == target && last.source + last.bytes == source)
            {
                last.bytes += bytes;
                return;
            }
        }
        lastRun_ = list_.steps.size();
        list_.steps.push_back({ Step::Kind::Bytes, target, source, bytes, nullptr });
    }

    static constexpr size_t None = ~size_t(0);
    CopyList& list_;
    const int choice_, targetLayout_, sourceLayout_;
    std::vector<const TypeDescription*> marked_;
    size_t lastRun_ = None;
};

// ---------------------------------------------------------------- copying

struct ListKey
{
    const FieldTable* table;
    int choice, targetLayout, sourceLayout;
    bool operator==(const ListKey&) const = default;
};
struct ListKeyHash
{
    size_t operator()(const ListKey& key) const
    {
        return std::hash<const void*>()(key.table) ^ static_cast<size_t>(key.choice << 2 | key.targetLayout << 1 | key.sourceLayout);
    }
};
inline std::unordered_map<ListKey, CopyList, ListKeyHash> g_lists;

inline const CopyList& ListFor(const Copier& copier, const FieldTable* table)
{
    const auto [at, isNew] = g_lists.try_emplace({ table, copier.choice, copier.targetLayout, copier.sourceLayout });
    if (isNew) ListWriter(at->second, copier.choice, copier.targetLayout, copier.sourceLayout).WriteChain(table);
    return at->second;
}

inline void Run(const CopyList& list, Copier& copier, int walk, const FieldTable* table)
{
    char* const target = copier.target;
    const char* const source = copier.source;
    for (const Step& step : list.steps)
    {
        switch (step.kind)
        {
        case Step::Kind::Bytes:
            if (step.bytes == sizeof(uint32_t)) At<uint32_t>(target, step.target) = At<uint32_t>(source, step.source);
            else memcpy(target + step.target, source + step.source, step.bytes);
            break;
        case Step::Kind::Text:
            memcpy(target + step.target, source + step.source, strlen(source + step.source) + 1);
            break;
        case Step::Kind::Mark:
            step.field->overriddenIn = walk;
            break;
        case Step::Kind::ShippedWalk:
            copier.target = target + step.target;
            copier.source = source + step.source;
            reinterpret_cast<WalkFieldsFn*>(g_client + WalkFieldsSite.rva)(&copier, walk, table, step.field, 1);
            copier.target = target;
            copier.source = source;
            break;
        }
    }
}

// Neither comparing nor describing, for which the shipped code stops at every field.
inline bool IsPlainCopy(const Copier& copier)
{
    const auto isLayout = [](int layout) { return layout == 0 || layout == 1; };
    return copier.copies && !copier.compares && !copier.describes && !copier.onField && isLayout(copier.targetLayout) && isLayout(copier.sourceLayout);
}

inline bool IsPrepared(const FieldTable* table)
{
    for (; table; table = table->base)
        if (!table->chainsValidated || !table->packedOffsetsComputed) return false;
    return true;
}

// Whether the console variable may name this entity. One whose value is kept as text only is left to the shipped function.
inline bool MayBeWatched(int entityIndex)
{
    const char* const variable = At<const char*>(g_client, RvaWatchedEntity);
    const char* const text = At<const char*>(variable, VariableText);
    return (text && *text) || At<int>(variable, VariableInteger) == entityIndex;
}

// CPredictionCopy::TransferData. Returns the number of differences, which only comparing finds.
inline int Transfer(Copier* copier, const char* operation, int entityIndex, FieldTable* table)
{
    if (!IsPlainCopy(*copier) || !IsPrepared(table) || MayBeWatched(entityIndex)) return g_shippedTransfer(copier, operation, entityIndex, table);
    const CopyList& list = ListFor(*copier, table);
    if (list.shippedOnly) return g_shippedTransfer(copier, operation, entityIndex, table);
    copier->watched = nullptr;
    copier->operation = operation;
    Run(list, *copier, ++At<int>(g_client, RvaWalkNumber), table);
    return copier->differences;
}

// ---------------------------------------------------------------- installing

// Game thread, between frames. nullptr when done, else why not.
inline const char* Install(unsigned char* client)
{
    if (g_patch.Installed()) return "already installed";
    if (!enginepatch::MatchesBuild(client, WalkFieldsSite) || !enginepatch::MatchesBuild(client, WalkBasesSite)) return "the walk over the fields differs from the known build";
    g_client = client;
    return g_patch.Install(client, TransferSite, TransferMoved, &Transfer, g_shippedTransfer);
}

// Game thread, between frames.
inline const char* Remove()
{
    const char* const why = g_patch.Remove();
    g_lists.clear();
    return why;
}
}
