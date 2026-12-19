#include "key_values_bridge.h"

#include <string>

#include "KeyValues.h"

namespace g64ms {

namespace {

using SdkKeyValues = ::KeyValues;

void appendChildren(VmtDoc& doc, uint32_t parent, SdkKeyValues& tree) {
    for (SdkKeyValues* key = tree.GetFirstSubKey(); key; key = key->GetNextKey()) {
        const char* name = key->GetName();
        switch (key->GetDataType()) {
            case SdkKeyValues::TYPE_NONE:
                appendChildren(doc, doc.appendSection(parent, name), *key);
                break;
            case SdkKeyValues::TYPE_STRING: doc.appendString(parent, name, key->GetString()); break;
            case SdkKeyValues::TYPE_INT: doc.appendInt(parent, name, key->GetInt()); break;
            case SdkKeyValues::TYPE_FLOAT: doc.appendFloat(parent, name, key->GetFloat()); break;
            case SdkKeyValues::TYPE_UINT64: doc.appendUInt64(parent, name, key->GetUint64()); break;
            default: break;
        }
    }
}

// A key of a tree under construction: sub keys are appended as they come, so duplicate names stay (SetInt and its kind on the
// parent would merge them).
SdkKeyValues* buildKey(const VmtDoc& doc, uint32_t node) {
    const VmtNode& source = doc.node(node);
    auto* key = new SdkKeyValues(std::string(source.key).c_str());
    switch (source.type) {
        case VmtType::Section:
            for (uint32_t child = doc.firstChild(node); child != VmtDoc::kNone; child = doc.next(child)) key->AddSubKey(buildKey(doc, child));
            break;
        case VmtType::String: key->SetStringValue(std::string(source.text).c_str()); break;
        case VmtType::Int: key->SetInt(nullptr, source.intValue); break;
        case VmtType::Float: key->SetFloat(nullptr, source.floatValue); break;
        case VmtType::UInt64: key->SetUint64(nullptr, source.uint64Value); break;
    }
    return key;
}

}   // namespace

std::unique_ptr<VmtDoc> VmtFromKeyValues(KeyValues& root) {
    SdkKeyValues& tree = reinterpret_cast<SdkKeyValues&>(root);
    auto doc = std::make_unique<VmtDoc>();
    appendChildren(*doc, doc->appendSection(VmtDoc::kNone, tree.GetName()), tree);
    return doc;
}

void DeleteKeyValues(KeyValues* tree) {
    if (tree) reinterpret_cast<SdkKeyValues*>(tree)->deleteThis();
}

KeyValues* NewKeyValues(const char* name) { return reinterpret_cast<KeyValues*>(new SdkKeyValues(name)); }

std::vector<KeyValueText> TextValues(KeyValues& tree) {
    std::vector<KeyValueText> values;
    for (SdkKeyValues* key = reinterpret_cast<SdkKeyValues&>(tree).GetFirstSubKey(); key; key = key->GetNextKey()) {
        if (key->GetDataType() == SdkKeyValues::TYPE_NONE) continue;
        values.push_back({key->GetName(), key->GetString()});
    }
    return values;
}

KeyValues* KeyValuesProxyBridge::build(const VmtDoc& doc, uint32_t node) { return reinterpret_cast<KeyValues*>(buildKey(doc, node)); }

void KeyValuesProxyBridge::release(KeyValues* keyValues) { DeleteKeyValues(keyValues); }

}   // namespace g64ms
