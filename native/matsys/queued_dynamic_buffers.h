// The dynamic vertex and index buffers of the queued render context.
//
// The shader API's dynamic buffers are written by whoever holds them while the render thread may still be drawing from the same memory
// (the previous frame's recorded draws). The game thread therefore never gets the shader API's buffer: it gets a front object over its own
// memory. Unlock records what was written (copied into the frame buffer) and the render thread writes it into the shader API's buffer, the
// twin, in command order. A bind of a front buffer is recorded with the twin's position: the twin places data where its own cursor is, which
// is not where the front put it, so every bind carries the difference.
#pragma once
#include <cstdint>
#include <functional>
#include <vector>

#include "materialsystem/imesh.h"

#include "frame_buffer.h"
#include "render_queue.h"

namespace g64ms {

class DynamicVertexFront final : public IVertexBuffer {
public:
    // The twin is asked for on the render thread (`executor` is what the queue passes to commands); it may be null, then nothing is drawn.
    using TwinSource = std::function<IVertexBuffer*(void* executor)>;

    DynamicVertexFront(RenderQueue& queue, VertexFormat_t format, int capacityVertices, TwinSource twin);

    // ---- what the context does with it
    // Translates a bind of this buffer for the render thread: the twin and the bind arguments moved by the twin's offset. Render thread only.
    struct Bind {
        IVertexBuffer* buffer;
        int offsetInBytes;
        int firstVertex;
    };
    Bind translate(void* executor, int offsetInBytes, int firstVertex);
    int vertexBytes() const { return stride_; }

    // ---- IVertexBuffer
    int VertexCount() const override { return cursor_; }
    VertexFormat_t GetVertexFormat() const override { return format_; }
    bool IsDynamic() const override { return true; }
    void BeginCastBuffer(VertexFormat_t) override {}
    void EndCastBuffer() override {}
    int GetRoomRemaining() const override { return capacity_ - cursor_; }
    bool Lock(int vertexCount, bool append, VertexDesc_t& desc) override;
    void Unlock(int vertexCount, VertexDesc_t& desc) override;
    void Spew(int, const VertexDesc_t&) override {}
    void ValidateData(int, const VertexDesc_t&) override {}

    struct Upload;   // the recorded command
    static void run(void* executor, const void* payload);

private:
    RenderQueue& queue_;
    VertexFormat_t format_;
    int stride_ = 0;
    int capacity_;
    TwinSource twin_;
    std::vector<uint8_t> store_;   // game thread only
    int cursor_ = 0;
    int lockedFirst_ = 0;
    bool locked_ = false;
    int twinOffset_ = 0;           // render thread only: where the twin put the last upload minus where this put it
    IVertexBuffer* twinBuffer_ = nullptr;
};

class DynamicIndexFront final : public IIndexBuffer {
public:
    using TwinSource = std::function<IIndexBuffer*(void* executor)>;

    DynamicIndexFront(RenderQueue& queue, int capacityIndices, TwinSource twin);

    struct Bind {
        IIndexBuffer* buffer;
        int offsetInBytes;
    };
    Bind translate(void* executor, int offsetInBytes);

    int IndexCount() const override { return cursor_; }
    MaterialIndexFormat_t IndexFormat() const override { return MATERIAL_INDEX_FORMAT_16BIT; }
    bool IsDynamic() const override { return true; }
    void BeginCastBuffer(MaterialIndexFormat_t) override {}
    void EndCastBuffer() override {}
    int GetRoomRemaining() const override { return capacity_ - cursor_; }
    bool Lock(int indexCount, bool append, IndexDesc_t& desc) override;
    void Unlock(int indexCount, IndexDesc_t& desc) override;
    void ModifyBegin(bool, int, int, IndexDesc_t& desc) override;
    void ModifyEnd(IndexDesc_t&) override {}
    void Spew(int, const IndexDesc_t&) override {}
    void ValidateData(int, const IndexDesc_t&) override {}

    struct Upload;
    static void run(void* executor, const void* payload);

private:
    RenderQueue& queue_;
    int capacity_;
    TwinSource twin_;
    std::vector<uint16_t> store_;
    int cursor_ = 0;
    int lockedFirst_ = 0;
    bool locked_ = false;
    int twinOffset_ = 0;           // in indices
    IIndexBuffer* twinBuffer_ = nullptr;
};

}   // namespace g64ms
