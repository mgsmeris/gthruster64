// The occlusion query objects of IMatRenderContext, as stock's COcclusionQueryMgr keeps them (materialsystem.dll 0x47860-
// 0x47F90). Each object the game holds is a ring of four shader API queries: Begin uses the next one, so a query is reused
// only four issues later, when the GPU is long past it. The game never waits for the GPU: it reads the last result that
// came back, -1 (OCCLUSION_QUERY_RESULT_PENDING) until the first one has.
//
// Who calls what: the object is made on the game thread (create) and its queries on the thread that executes the
// context (makeQueries; stock queues OnCreateOcclusionQueryObject). Every other call but lastResult runs on that executing
// thread; lastResult is the game thread's read of what poll and begin stored.
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "shaderapi/ishaderapi.h"

namespace g64ms {

class OcclusionQueries {
public:
    explicit OcclusionQueries(IShaderAPI& api) : api_(api) {}
    ~OcclusionQueries() {
        for (auto& [handle, object] : objects_) destroyQueries(*object);
    }
    OcclusionQueries(const OcclusionQueries&) = delete;
    OcclusionQueries& operator=(const OcclusionQueries&) = delete;

    // The handle the game gets; no shader API call (stock 0x47950).
    OcclusionQueryObjectHandle_t create() {
        auto object = std::make_unique<Object>();
        const auto handle = reinterpret_cast<OcclusionQueryObjectHandle_t>(object.get());
        std::lock_guard lock(mutex_);
        objects_.emplace(handle, std::move(object));
        return handle;
    }

    // OnCreateOcclusionQueryObject (0x47F20): the four shader API queries.
    void makeQueries(OcclusionQueryObjectHandle_t handle) {
        if (Object* object = find(handle))
            for (ShaderAPIOcclusionQuery_t& query : object->queries) query = api_.CreateOcclusionQueryObject();
    }

    // DestroyOcclusionQueryObject (0x47A40): runs after every recorded use of the handle.
    void destroy(OcclusionQueryObjectHandle_t handle) {
        std::unique_ptr<Object> object;
        {
            std::lock_guard lock(mutex_);
            auto found = objects_.find(handle);
            if (found == objects_.end()) return;
            object = std::move(found->second);
            objects_.erase(found);
        }
        destroyQueries(*object);
    }

    // ResetOcclusionQueryObject (0x47F60): forgets the result and the queries in flight.
    void reset(OcclusionQueryObjectHandle_t handle) {
        Object* object = find(handle);
        if (!object) return;
        for (bool& issued : object->issued) issued = false;
        object->lastResult.store(OCCLUSION_QUERY_RESULT_PENDING, std::memory_order_relaxed);
    }

    // BeginOcclusionQueryDrawing (0x47860): the next query of the ring. One still in flight from four issues ago is waited
    // for first, as stock does; its result counts.
    void begin(OcclusionQueryObjectHandle_t handle) {
        Object* object = find(handle);
        if (!object) return;
        const ShaderAPIOcclusionQuery_t query = object->queries[object->current];
        if (!query) return;
        if (object->issued[object->current]) {
            int pixels;
            while ((pixels = api_.OcclusionQuery_GetNumPixelsRendered(query, true)) == OCCLUSION_QUERY_RESULT_PENDING)
                std::this_thread::yield();
            if (pixels >= 0) object->lastResult.store(pixels, std::memory_order_relaxed);
            object->issued[object->current] = false;
        }
        api_.BeginOcclusionQueryDrawing(query);
    }

    // EndOcclusionQueryDrawing (0x47B80).
    void end(OcclusionQueryObjectHandle_t handle) {
        Object* object = find(handle);
        if (!object) return;
        const ShaderAPIOcclusionQuery_t query = object->queries[object->current];
        if (!query) return;
        api_.EndOcclusionQueryDrawing(query);
        object->issued[object->current] = true;
        object->current = (object->current + 1) % kRing;
    }

    // OcclusionQuery_IssueNumPixelsRenderedQuery (0x47E80): takes in every result that is back, without waiting. A failed
    // query is dropped and leaves the last result as it was.
    void poll(OcclusionQueryObjectHandle_t handle) {
        Object* object = find(handle);
        if (!object) return;
        for (int i = 0; i < kRing; ++i) {
            const int slot = (object->current + i) % kRing;
            if (!object->queries[slot] || !object->issued[slot]) continue;
            const int pixels = api_.OcclusionQuery_GetNumPixelsRendered(object->queries[slot], false);
            if (pixels == OCCLUSION_QUERY_RESULT_PENDING) continue;
            if (pixels >= 0) object->lastResult.store(pixels, std::memory_order_relaxed);
            object->issued[slot] = false;
        }
    }

    // The last result that came back (0x47DE0 without its poll); -1 until one has.
    int lastResult(OcclusionQueryObjectHandle_t handle) const {
        const Object* object = find(handle);
        return object ? object->lastResult.load(std::memory_order_relaxed) : OCCLUSION_QUERY_RESULT_PENDING;
    }

private:
    static constexpr int kRing = 4;
    struct Object {
        ShaderAPIOcclusionQuery_t queries[kRing] = {};
        bool issued[kRing] = {};
        int current = 0;
        std::atomic<int> lastResult{OCCLUSION_QUERY_RESULT_PENDING};
    };

    Object* find(OcclusionQueryObjectHandle_t handle) const {
        std::lock_guard lock(mutex_);
        auto found = objects_.find(handle);
        return found == objects_.end() ? nullptr : found->second.get();
    }
    void destroyQueries(Object& object) {
        for (ShaderAPIOcclusionQuery_t& query : object.queries)
            if (query) {
                api_.DestroyOcclusionQueryObject(query);
                query = ShaderAPIOcclusionQuery_t{};
            }
    }

    IShaderAPI& api_;
    mutable std::mutex mutex_;
    std::unordered_map<OcclusionQueryObjectHandle_t, std::unique_ptr<Object>> objects_;
};

}   // namespace g64ms
