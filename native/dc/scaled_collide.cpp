#include "scaled_collide.h"

#include <windows.h>

#include <cstring>

namespace g64dc {
namespace {

// IPhysicsCollision slots used (read from the stock DLL's scaling function).
constexpr int kConvexFromVerts = 1;
constexpr int kConvertConvexToCollide = 14;
constexpr int kCreateQueryModel = 42;
constexpr int kDestroyQueryModel = 43;
constexpr int kVCollideUnload = 37;
// ICollisionQuery slots.
constexpr int kQueryConvexCount = 1;
constexpr int kQueryTriangleCount = 2;
constexpr int kQueryTriangleVerts = 4;

constexpr size_t kFloatsPerTriangle = 9;   // three vertices of three floats
constexpr size_t kFloatsPerVertex = 3;
constexpr int kCopyReferenceCount = 1;

template <class R, class... A>
R call(void* object, int slot, A... args) {
    using Fn = R (*)(void*, A...);
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(object))[slot])(object, args...);
}

// tier0's IMemAlloc, which the physics module frees with: g_pMemAlloc is an exported pointer to the allocator, Alloc is
// slot 1 and Free slot 5 of its vtable.
constexpr int kAllocSlot = 1, kFreeSlot = 5;

void* memAlloc() {
    static void* const allocator = [] {
        const HMODULE tier0 = GetModuleHandleW(L"tier0.dll");
        void** variable = tier0 ? reinterpret_cast<void**>(GetProcAddress(tier0, "g_pMemAlloc")) : nullptr;
        return variable ? *variable : nullptr;
    }();
    return allocator;
}

void* tier0Alloc(size_t bytes) {
    void* allocator = memAlloc();
    return allocator ? call<void*>(allocator, kAllocSlot, bytes) : nullptr;
}

void tier0Free(void* memory) {
    void* allocator = memAlloc();
    if (allocator && memory) call<void>(allocator, kFreeSlot, memory);
}

// One solid rebuilt at `scale`, or null when the physics module cannot read or rebuild it.
void* scaleSolid(void* physics, void* solid, float scale) {
    void* query = call<void*>(physics, kCreateQueryModel, solid);
    if (!query) return nullptr;
    const int convexCount = call<int>(query, kQueryConvexCount);
    std::vector<void*> convexes;
    for (int convex = 0; convex < convexCount; ++convex) {
        const int triangles = call<int>(query, kQueryTriangleCount, convex);
        std::vector<float> vertices(static_cast<size_t>(triangles > 0 ? triangles : 0) * kFloatsPerTriangle);
        std::vector<float*> pointers;
        for (int triangle = 0; triangle < triangles; ++triangle) {
            float* corners = vertices.data() + static_cast<size_t>(triangle) * kFloatsPerTriangle;
            call<void>(query, kQueryTriangleVerts, convex, triangle, corners);
            for (size_t i = 0; i < kFloatsPerTriangle; ++i) corners[i] *= scale;
            for (size_t corner = 0; corner < 3; ++corner) pointers.push_back(corners + corner * kFloatsPerVertex);
        }
        void* made = call<void*>(physics, kConvexFromVerts, pointers.data(), static_cast<int>(pointers.size()));
        if (!made) {
            call<void>(physics, kDestroyQueryModel, query);
            return nullptr;
        }
        convexes.push_back(made);
    }
    call<void>(physics, kDestroyQueryModel, query);
    return call<void*>(physics, kConvertConvexToCollide, convexes.data(), static_cast<int>(convexes.size()));
}

}   // namespace

// The stock object: a vtable, a reference count, the scale and the vcollide_t the callers get (at +0x18).
struct ScaledCollide {
    void** vtable;
    int64_t references;
    float scale;
    uint32_t padding;
    VCollideImage collide;
};
static_assert(offsetof(ScaledCollide, collide) == 0x18 && sizeof(ScaledCollide) == 0x30, "CStudioVCollide layout");

const VCollideImage* ScaledCollideSet::find(float scale) const {
    for (const ScaledCollide* copy : copies_)
        if (copy->scale == scale) return &copy->collide;
    return nullptr;
}

const VCollideImage* ScaledCollideSet::add(const VCollideImage& source, float scale) {
    static void* vtable[2] = {};   // nothing outside this DLL calls through it; the slots exist so the object has the stock shape
    auto* copy = static_cast<ScaledCollide*>(tier0Alloc(sizeof(ScaledCollide)));
    if (!copy) return nullptr;
    copy->vtable = vtable;
    copy->references = kCopyReferenceCount;
    copy->padding = 0;
    copy->scale = scale;
    copy->collide.solidCountAndPacked = source.solidCountAndPacked;
    copy->collide.descSize = source.descSize;
    copy->collide.pad = 0;
    const unsigned count = source.solidCount();
    copy->collide.solids = static_cast<void**>(tier0Alloc(count * sizeof(void*)));
    copy->collide.keyValues = static_cast<char*>(tier0Alloc(source.descSize));
    if (!copy->collide.solids || !copy->collide.keyValues) {
        tier0Free(copy->collide.solids);
        tier0Free(copy->collide.keyValues);
        tier0Free(copy);
        return nullptr;
    }
    for (unsigned i = 0; i < count; ++i) copy->collide.solids[i] = scaleSolid(physics_, source.solids[i], scale);
    std::memcpy(copy->collide.keyValues, source.keyValues, source.descSize);
    copies_.push_back(copy);
    return &copy->collide;
}

std::vector<const VCollideImage*> ScaledCollideSet::images() const {
    std::vector<const VCollideImage*> sets;
    for (const ScaledCollide* copy : copies_) sets.push_back(&copy->collide);
    return sets;
}

void ScaledCollideSet::clear() {
    for (ScaledCollide* copy : copies_) {
        call<void>(physics_, kVCollideUnload, &copy->collide);
        tier0Free(copy);
    }
    copies_.clear();
}

}   // namespace g64dc
