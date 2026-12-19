// The host's VStudioDataCache005 as the studiorender DLL sees it (stock, ours, or a fake of either): serves the vertex
// file of a model by the address of its header. Shared by the fake host of the scripted scene and by the trace replay.
#pragma once
#include "sr_trace.h"

#include <cstring>
#include <unordered_map>

namespace sr {

class StubDataCache {
public:
    StubDataCache() : object_{vtable().slots, this} {}
    StubDataCache(const StubDataCache&) = delete;
    StubDataCache& operator=(const StubDataCache&) = delete;

    // The COM-style object a candidate is connected to: a pointer to a pointer to the slot table.
    void* object() { return &object_; }
    // `vertexFile` is the model's .vvd, or null when the model has none (CacheVertexData then answers null).
    void add(const void* header, const void* vertexFile) { files_[header] = vertexFile; }
    const void* vertexFile(const void* header) const {
        const auto found = files_.find(header);
        return found == files_.end() ? nullptr : found->second;
    }

    // A factory that answers only "VStudioDataCache005", with `answer` (this object or a proxy of it).
    static CreateInterfaceFn factoryFor(void* answer) {
        static void* current;
        current = answer;
        return [](const char* name, int* code) -> void* {
            const bool match = strcmp(name, "VStudioDataCache005") == 0;
            if (code) *code = match ? 0 : 1;
            return match ? current : nullptr;
        };
    }

private:
    struct Object {
        void** vptr;
        StubDataCache* owner;
    } object_;
    std::unordered_map<const void*, const void*> files_;

    struct Table {
        void* slots[kDataCacheSlotCount];
        Table() {
            slots[0] = (void*)&connect;
            slots[1] = (void*)&noop;
            slots[2] = (void*)&query;
            slots[3] = (void*)&init;
            slots[4] = (void*)&noop;
            slots[kDataCacheVerifyHeaders] = (void*)&verify;
            slots[kDataCacheCacheVertexData] = (void*)&cache;
        }
    };
    static Table& vtable() { static Table table; return table; }
    static bool connect(void*, CreateInterfaceFn) { return true; }
    static void noop(void*) {}
    static void* query(void*, const char*) { return nullptr; }
    static int init(void*) { return 0; }
    static bool verify(void*, void*) { return true; }
    static void* cache(void* self, void* header) {
        return const_cast<void*>(static_cast<Object*>(self)->owner->vertexFile(header));
    }
};

}   // namespace sr
