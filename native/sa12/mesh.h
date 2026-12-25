// Meshes of the D3D12 shader API (IMesh, IVertexBuffer, IIndexBuffer). Included by
// shaderapi12.cpp after the interface headers, frame.h and the reference meshbase.h.
//
// Memory:
//   - dynamic data is written by the game straight into upload memory: a stream per kind
//     (dynamic mesh vertices, its indices, dynamic vertex/index buffers), a chain of mapped
//     blocks per frame slot, reused when that slot's fence has passed;
//   - static data lives in default-heap buffers. Unlock copies what was written from upload
//     memory; a rewrite of a buffer the GPU may still read gets a new buffer, and the old one
//     is released when the frames that used it are done.
// Dynamic meshes follow the reference (meshdx8.cpp): locks append until the mesh is drawn,
// indices are written relative to the window the vertices are in (desc.m_nFirstVertex), and a
// window never holds more than 65536 vertices so that 16-bit indices reach every vertex.
#pragma once
#include <d3d12.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <vector>
#include "heaps.h"
#include "meshheap.h"
#include "parallel.h"

namespace sa12
{
// The device is gone or out of memory: logs why, tells the player and ends the game (shaderapi12.cpp).
[[noreturn]] void DeviceLost(const char* where, HRESULT hr);

// ---------------------------------------------------------------- upload streams

struct Alloc { uint8_t* cpu = nullptr; D3D12_GPU_VIRTUAL_ADDRESS va = 0; uint64_t offset = 0; ID3D12Resource* block = nullptr; };

class Stream
{
public:
    static constexpr uint64_t BlockSize = 8ull << 20;
    ID3D12Device* dev = nullptr;
    uint64_t bytesThisFrame = 0;
    static inline std::atomic<uint64_t> blocksMade{ 0 };       // by every stream (the tests' view)

    // Space in the current block of this frame slot; a new block when it does not fit.
    Alloc Take(uint64_t bytes, uint64_t align)
    {
        Slot& s = slots[slot];
        if (s.used == s.blocks.size() || Align(s.cursor, align) + bytes > s.blocks[s.used].size)
        {
            if (s.used < s.blocks.size() && s.cursor) s.used++;
            if (s.used == s.blocks.size() || s.blocks[s.used].size < bytes) NewBlock(s, bytes);
            s.cursor = 0;
        }
        Block& b = s.blocks[s.used];
        s.cursor = Align(s.cursor, align);
        Alloc a{ b.cpu + s.cursor, b.res->GetGPUVirtualAddress() + s.cursor, s.cursor, b.res.Get() };
        s.cursor += bytes;
        bytesThisFrame += bytes;
        return a;
    }
    // The current block, as Take would continue it (for appends that must stay in one block).
    bool Fits(uint64_t bytes, uint64_t align) const
    {
        const Slot& s = slots[slot];
        return s.used < s.blocks.size() && Align(s.cursor, align) + bytes <= s.blocks[s.used].size;
    }
    // A frame slot whose fence has passed is used again.
    void Begin(UINT frameSlot)
    {
        slot = frameSlot;
        Slot& s = slots[slot];
        s.used = 0; s.cursor = 0;
        bytesThisFrame = 0;
    }
    // A block for each frame slot now, so that the first frames that write here make none (8 MB take 6 ms and more).
    void Reserve() { for (auto& s : slots) if (s.blocks.empty()) NewBlock(s, BlockSize); }
    void Release() { for (auto& s : slots) { s.blocks.clear(); s.used = 0; s.cursor = 0; } blockBytes = 0; }
    uint64_t BlockBytes() const { return blockBytes; }

    static uint64_t Align(uint64_t v, uint64_t a) { return a <= 1 ? v : (v + a - 1) / a * a; }

private:
    struct Block { ComPtr<ID3D12Resource> res; uint8_t* cpu = nullptr; uint64_t size = 0; };
    struct Slot { std::vector<Block> blocks; size_t used = 0; uint64_t cursor = 0; };
    Slot slots[Frame::Frames];
    UINT slot = 0;
    uint64_t blockBytes = 0;    // all blocks of all slots

    void NewBlock(Slot& s, uint64_t need)
    {
        Block b;
        b.size = need > BlockSize ? Align(need, 1 << 16) : BlockSize;
        D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_UPLOAD };
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = b.size; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b.res));
        D3D12_RANGE none{ 0, 0 };
        if (SUCCEEDED(hr)) hr = b.res->Map(0, &none, reinterpret_cast<void**>(&b.cpu));
        if (FAILED(hr)) DeviceLost("upload memory", hr);
        blockBytes += b.size;
        s.blocks.insert(s.blocks.begin() + ptrdiff_t(s.used), std::move(b));
        blocksMade.fetch_add(1, std::memory_order_relaxed);
    }
};

// ---------------------------------------------------------------- static buffers

// Default-heap memory of a mesh's vertices or indices: a range of a shared buffer (meshheap.h), or a buffer of its own.
struct GpuBuffer
{
    ComPtr<ID3D12Resource> res;
    uint64_t size = 0;
    MeshHeap::Range range;         // size 0: `res` is this mesh's alone
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;   // of a buffer of its own; a shared one's is the heap's

    D3D12_GPU_VIRTUAL_ADDRESS Address() const { return res->GetGPUVirtualAddress() + range.offset; }
};

// A default-heap buffer that can be rewritten: each rewrite of a buffer the GPU may still read
// goes to a new buffer; retired ones are freed once their last frame's fence has passed. The
// memory of a texture placed in a shared heap goes back to it then. Descriptor heaps whose views
// the GPU may still read go the same way.
class Retire
{
public:
    TextureHeaps* heaps = nullptr;
    MeshHeap* meshes = nullptr;
    void Add(ComPtr<ID3D12Resource> r, uint64_t fence, const Place& place = {}) { if (r) list.push_back({ std::move(r), fence, place, {} }); }
    void Add(GpuBuffer&& b, uint64_t fence) { if (b.res) list.push_back({ std::move(b.res), fence, {}, b.range }); b = GpuBuffer{}; }
    void Add(ComPtr<ID3D12DescriptorHeap> h, uint64_t fence) { if (h) list.push_back({ std::move(h), fence, {}, {} }); }
    void Collect(uint64_t completed)
    {
        while (!list.empty() && list.front().fence <= completed)
        {
            const Item done = std::move(list.front());
            list.pop_front();
            if (heaps && done.place.size) heaps->Give(done.place);
            if (meshes && done.range.size) meshes->Give(done.range, done.object.Get());
        }
    }
    void Clear() { list.clear(); }
    uint64_t Newest() const { return list.empty() ? 0 : list.back().fence; }   // the tests' view
private:
    struct Item { ComPtr<IUnknown> object; uint64_t fence; Place place; MeshHeap::Range range; };
    std::deque<Item> list;
};

inline void MakeMeshBuffer(ID3D12Device* dev, GpuBuffer& b, uint64_t bytes)
{
    D3D12_HEAP_PROPERTIES hp{ D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width = bytes; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    b = GpuBuffer{};
    HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b.res));
    if (FAILED(hr)) DeviceLost("a mesh buffer", hr);
    b.size = bytes;
}
}  // namespace sa12
#include "color_pool.h"
namespace sa12
{
// What a draw reads: vertex streams and the index buffer, by GPU address.
struct StreamBind
{
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    UINT size = 0, stride = 0;
    VertexFormat_t format = 0;
};
struct IndexBind
{
    D3D12_GPU_VIRTUAL_ADDRESS va = 0;
    UINT size = 0;
    DXGI_FORMAT format = DXGI_FORMAT_R16_UINT;
};

inline int VertexSize(VertexFormat_t f)
{
    VertexDesc_t d;
    ComputeVertexDesc(nullptr, f, d);
    return d.m_ActualVertexSize;
}

// D3D12 topology of a Source primitive type (the reference's ComputeMode; quads, polygons and
// line loops arrive as indexed triangles or lines from the mesh builder).
inline D3D12_PRIMITIVE_TOPOLOGY Topology(MaterialPrimitiveType_t t)
{
    switch (t)
    {
    case MATERIAL_POINTS: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    case MATERIAL_LINES: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    case MATERIAL_TRIANGLE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    case MATERIAL_LINE_STRIP: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
    default: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    }
}

// ---------------------------------------------------------------- vertex layout

// D3D9 declaration types, as the reference's VertexElementToDeclType gives them.
enum DeclType : uint8_t { T_F1, T_F2, T_F3, T_F4, T_COLOR, T_UBYTE4, T_SHORT2, T_SHORT4 };

inline DXGI_FORMAT DeclFormat(DeclType t)
{
    switch (t)
    {
    case T_F1: return DXGI_FORMAT_R32_FLOAT;
    case T_F2: return DXGI_FORMAT_R32G32_FLOAT;
    case T_F3: return DXGI_FORMAT_R32G32B32_FLOAT;
    case T_F4: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case T_COLOR: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case T_UBYTE4: return DXGI_FORMAT_R8G8B8A8_UINT;
    case T_SHORT2: return DXGI_FORMAT_R16G16_SINT;
    default: return DXGI_FORMAT_R16G16B16A16_SINT;
    }
}

// One vertex element: stream 0 = the mesh, 1 = colour mesh (static lighting), 2 = flex deltas.
struct Element { uint8_t stream, usage, index; DeclType type; uint16_t offset; };

// The reference's ComputeVertexSpec (vertexdecl.cpp), D3D9 usages: 0 position, 1 blend weight,
// 2 blend indices, 3 normal, 5 texcoord, 6 tangent, 7 binormal, 10 colour.
inline int VertexSpec(VertexFormat_t fmt, bool staticLit, Element* e)
{
    int n = 0, offset = 0;
    bool comp = CompressionType(fmt) == VERTEX_COMPRESSION_ON;
    auto add = [&](uint8_t usage, uint8_t index, DeclType t, int size)
    {
        e[n++] = Element{ 0, usage, index, t, uint16_t(offset) };
        offset += size;
    };
    if (fmt & VERTEX_POSITION) add(0, 0, T_F3, 12);
    int normalOffset = -1;
    if (NumBoneWeights(fmt) > 0) add(1, 0, comp ? T_SHORT2 : T_F2, comp ? 4 : 8);
    if (fmt & VERTEX_BONE_INDEX) add(2, 0, T_COLOR, 4);
    if (fmt & VERTEX_NORMAL) { normalOffset = offset; add(3, 0, comp ? T_UBYTE4 : T_F3, comp ? 4 : 12); }
    if (fmt & VERTEX_COLOR) add(10, 0, T_COLOR, 4);
    if (fmt & VERTEX_SPECULAR) add(10, 1, T_COLOR, 4);
    for (int j = 0; j < VERTEX_MAX_TEXTURE_COORDINATES; j++)
    {
        int c = TexCoordSize(j, fmt);
        if (c > 0) add(5, uint8_t(j), DeclType(T_F1 + c - 1), 4 * c);
    }
    if (fmt & VERTEX_TANGENT_S) add(6, 0, T_F3, 12);
    if (fmt & VERTEX_TANGENT_T) add(7, 0, T_F3, 12);
    int ud = UserDataSize(fmt);
    if (ud > 0)
    {
        if (comp && normalOffset >= 0)   // packed with the normal (COMBINEDTANGENTS_UBYTE4)
            e[n++] = Element{ 0, 6, 0, T_UBYTE4, uint16_t(normalOffset) };
        else add(6, 0, DeclType(T_F1 + ud - 1), 4 * ud);
    }
    if (staticLit) e[n++] = Element{ 1, 10, 1, T_COLOR, 0 };
    e[n++] = Element{ 2, 0, 1, T_F4, 0 };    // flex: position delta and wrinkle
    e[n++] = Element{ 2, 3, 1, T_F3, 16 };   // flex: normal delta
    return n;
}

// ---------------------------------------------------------------- meshes

class Mesh;
struct DrawCall { Mesh* mesh; const CPrimList* prims; int count; };
void ApiDrawMesh(const DrawCall& d);            // shaderapi12.cpp: the material draw
IShaderUtil* Util();                            // shaderapi12.cpp
void UploadToBuffer(GpuBuffer& dst, uint64_t offset, const void* src, uint64_t bytes);  // shaderapi12.cpp
Alloc UploadTemp(const void* src, uint64_t bytes, uint64_t align);                       // shaderapi12.cpp

// A mesh: vertices and indices, static (default heap, kept on the CPU too for ModifyBegin) or
// dynamic (written into CPU staging, uploaded when drawn). Vertex and index buffers made with
// CreateVertexBuffer/CreateIndexBuffer are meshes too.
class Mesh : public Stub_IMesh<Stub_IIndexBuffer<Stub_IVertexBuffer<IMesh>>>
{
public:
    VertexFormat_t format = 0;
    int stride = 0;
    bool dynamic = false;
    MaterialPrimitiveType_t type = MATERIAL_TRIANGLES;
    MaterialIndexFormat_t indexFormat = MATERIAL_INDEX_FORMAT_16BIT;
    std::vector<uint8_t> vtx;        // vertices (static: all; dynamic: this batch)
    std::vector<uint8_t> idx;        // 16-bit indices
    int vertexCount = 0, indexCount = 0;
    GpuBuffer gpuV, gpuI;
    // Written, not yet uploaded. A parallel run's thread clears one once the buffer is in place, and the others may read it then.
    std::atomic<bool> dirtyV{ false }, dirtyI{ false };
    uint32_t dirtyV0 = ~0u, dirtyV1 = 0, dirtyI0 = ~0u, dirtyI1 = 0;   // byte ranges to upload
    // dynamic batches
    bool drawn = true;
    Mesh* vertexOverride = nullptr;
    Mesh* indexOverride = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS batchV = 0, batchI = 0;   // uploaded this batch
    // The vertex of the buffer index 0 of a draw refers to: a model's groups share one buffer and each range of them counts its indices from its own first vertex
    // (Sa12SetMeshBaseVertex; the studio draws set it before each range).
    int baseVertex = 0;
    // The vertex the shader's vertex id counts from (Sa12SetMeshVertexIdBase): a flexed range has its morph's vertices numbered from its own first vertex.
    // 0 keeps the ids absolute in the buffer, as the other draws read them.
    int vertexIdBase = 0;
    // extra streams
    Mesh* colorMesh = nullptr; int colorOffset = 0;
    Mesh* flexMesh = nullptr; int flexOffset = 0;
    // locks
    int lockFirstV = 0, lockEndV = 0, lockFirstI = 0;   // the vertex lock's range, the index lock's start
    bool lockedV = false, lockedI = false;
    ColorPool::Range pooled;         // where its vertices are instead of in gpuV: a small colour mesh while the pool is on

    Mesh(VertexFormat_t f, bool dyn) : dynamic(dyn) { SetFormat(f); }

    void SetFormat(VertexFormat_t f)
    {
        format = f;
        stride = f ? VertexSize(f) : 0;
    }
    int MaxVertices() const { return stride ? (std::min)(int(DYNAMIC_VERTEX_BUFFER_MEMORY / stride), 65535) : 0; }

    // ---- IVertexBuffer
    int VertexCount() const override { return vertexCount; }
    VertexFormat_t GetVertexFormat() const override { return format; }
    bool IsDynamic() const override { return dynamic; }
    void BeginCastBuffer(VertexFormat_t f) override { SetFormat(f); }
    void BeginCastBuffer(MaterialIndexFormat_t f) override { indexFormat = f; }
    void EndCastBuffer() override {}
    int GetRoomRemaining() const override { return dynamic ? MaxVertices() - vertexCount : 0; }
    bool Lock(int n, bool append, VertexDesc_t& desc) override
    {
        if (n <= 0 || !stride || (SharedInRun() && RunHazard("a shared mesh locked")))
        {
            ComputeVertexDesc(nullptr, 0, desc);
            desc.m_nFirstVertex = 0; desc.m_nOffset = 0;
            return false;
        }
        if (dynamic && vertexCount + n > MaxVertices()) { vertexCount = 0; batchV = 0; indexCount = 0; batchI = 0; }   // full: start over; indices already appended pointed at the old vertices
        int first = dynamic ? vertexCount : (append ? vertexCount : 0);
        size_t need = size_t(first + n) * stride;
        if (vtx.size() < need) vtx.resize(need);
        ComputeVertexDesc(vtx.data() + size_t(first) * stride, format, desc);
        desc.m_nFirstVertex = first;
        desc.m_nOffset = uint32_t(first * stride);
        lockFirstV = first; lockEndV = first + n; lockedV = true;
        return true;
    }
    void Unlock(int n, VertexDesc_t&) override
    {
        if (!lockedV) return;
        lockedV = false;
        if (n < 0) n = 0;
        int end = lockFirstV + n;
        if (dynamic) { if (end > vertexCount) vertexCount = end; batchV = 0; return; }
        // As a Direct3D 9 buffer, a static mesh keeps all that was written in the lock: the engine unlocks a prop's baked vertex
        // colours with 0 vertices (engine.dll 0x10CCF8).
        if (n == 0) end = lockEndV;
        if (end > vertexCount) vertexCount = end;
        MarkV(uint32_t(lockFirstV * stride), uint32_t(end * stride));
    }
    void Spew(int, const VertexDesc_t&) override {}
    void ValidateData(int, const VertexDesc_t&) override {}

    // ---- IIndexBuffer
    int IndexCount() const override { return indexCount; }
    MaterialIndexFormat_t IndexFormat() const override { return indexFormat; }
    bool Lock(int n, bool append, IndexDesc_t& desc) override
    {
        if (SharedInRun() && RunHazard("a shared mesh locked")) n = 0;
        return LockIndices(n, dynamic || append ? indexCount : 0, desc);
    }
    void Unlock(int n, IndexDesc_t&) override
    {
        if (!lockedI) return;
        lockedI = false;
        if (n < 0) n = 0;
        int end = lockFirstI + n;
        if (end > indexCount) indexCount = end;
        if (dynamic) { batchI = 0; return; }
        MarkI(uint32_t(lockFirstI * 2), uint32_t(end * 2));
    }
    void ModifyBegin(bool readOnly, int first, int n, IndexDesc_t& desc) override
    {
        if (SharedInRun() && !readOnly && RunHazard("a shared mesh modified")) n = 0;
        LockIndices(n, first, desc);
        if (readOnly) lockedI = false;
    }
    void ModifyEnd(IndexDesc_t& desc) override { Unlock(0, desc); }
    void Spew(int, const IndexDesc_t&) override {}
    void ValidateData(int, const IndexDesc_t&) override {}

    // ---- IMesh
    void SetPrimitiveType(MaterialPrimitiveType_t t) override
    {
        if (Util() && !Util()->OnSetPrimitiveType(this, t)) return;
        if (type == t) return;
        if (SharedInRun() && RunHazard("a shared mesh's primitive type")) return;
        type = t;
    }
    void Draw(int first, int count) override
    {
        if (Util() && !Util()->OnDrawMesh(this, first, count)) { MarkAsDrawn(); return; }
        CPrimList p;
        if (first == -1 || count == 0)
        {
            p.m_FirstIndex = 0;
            p.m_NumIndices = (indexOverride ? indexOverride->indexCount : indexCount);
            if (type == MATERIAL_POINTS || type == MATERIAL_INSTANCED_QUADS) p.m_NumIndices = vertexCount;
        }
        else { p.m_FirstIndex = first; p.m_NumIndices = count; }
        DrawLists(&p, 1);
    }
    // copies of a mesh into a builder: nothing in the 2013 engine or GMod's material system
    // calls this on a hardware mesh (the queued context does not support it either)
    void CopyToMeshBuilder(int, int, int, int, int, CMeshBuilder&) override {}
    void Draw(CPrimList* lists, int n) override
    {
        if (Util() && !Util()->OnDrawMesh(this, lists, n)) { MarkAsDrawn(); return; }
        DrawLists(lists, n);
    }
    void SetColorMesh(IMesh* m, int offset) override
    {
        if (Util() && !Util()->OnSetColorMesh(this, m, offset)) return;
        if (SharedInRun())
        {
            MeshStreamOverride& o = RunStreams();
            o.colorMesh = static_cast<Mesh*>(m); o.colorOffset = offset;
            return;
        }
        colorMesh = static_cast<Mesh*>(m); colorOffset = offset;
    }
    void SetFlexMesh(IMesh* m, int offset) override
    {
        if (Util() && !Util()->OnSetFlexMesh(this, m, offset)) return;
        if (SharedInRun() && RunHazard("a shared mesh's flex stream")) return;
        flexMesh = static_cast<Mesh*>(m); flexOffset = offset;
        if (m) m->MarkAsDrawn();      // as the reference: its next fill starts a new batch
    }
    void DisableFlexMesh() override { SetFlexMesh(nullptr, 0); }
    void Spew(int, int, const MeshDesc_t&) override {}
    void ValidateData(int, int, const MeshDesc_t&) override {}
    void LockMesh(int nv, int ni, MeshDesc_t& desc) override
    {
        if (Util()) Util()->SyncMatrices();
        if (SharedInRun() && RunHazard("a shared mesh locked")) { nv = ni = 0; desc = MeshDesc_t{}; desc.m_pIndices = ScratchIndices(); return; }
        if (dynamic && drawn) NewBatch();
        if (vertexOverride) nv = 0;
        if (indexOverride) ni = 0;
        Lock(nv, false, static_cast<VertexDesc_t&>(desc));
        if (nv <= 0) desc.m_nFirstVertex = dynamic ? vertexCount : 0;
        if (type != MATERIAL_POINTS) LockIndices(ni, dynamic ? indexCount : 0, desc);
        else { desc.m_pIndices = ScratchIndices(); desc.m_nIndexSize = 0; desc.m_nFirstIndex = 0; static_cast<IndexDesc_t&>(desc).m_nOffset = 0; }
    }
    void UnlockMesh(int nv, int ni, MeshDesc_t& desc) override
    {
        Unlock(nv, static_cast<VertexDesc_t&>(desc));
        if (type != MATERIAL_POINTS) Unlock(ni, static_cast<IndexDesc_t&>(desc));
    }
    void ModifyBegin(int fv, int nv, int fi, int ni, MeshDesc_t& desc) override { ModifyBeginEx(false, fv, nv, fi, ni, desc); }
    void ModifyBeginEx(bool readOnly, int fv, int nv, int fi, int ni, MeshDesc_t& desc) override
    {
        if (SharedInRun() && !readOnly && RunHazard("a shared mesh modified")) { nv = ni = 0; }
        if (stride && nv > 0 && size_t(fv + nv) * stride <= vtx.size())
        {
            ComputeVertexDesc(vtx.data() + size_t(fv) * stride, format, desc);
            lockFirstV = fv; lockedV = !readOnly;
            if (!readOnly) MarkV(uint32_t(fv * stride), uint32_t((fv + nv) * stride));
        }
        else ComputeVertexDesc(nullptr, 0, desc);
        desc.m_nFirstVertex = fv;
        static_cast<VertexDesc_t&>(desc).m_nOffset = uint32_t(fv * stride);
        LockIndices(ni, fi, desc);
        if (readOnly) lockedI = false;
        else if (ni > 0) MarkI(uint32_t(fi * 2), uint32_t((fi + ni) * 2));
    }
    void ModifyEnd(MeshDesc_t&) override { lockedV = lockedI = false; }
    void MarkAsDrawn() override { drawn = true; }
    unsigned ComputeMemoryUsed() override { return unsigned(gpuV.size + pooled.bytes + gpuI.size); }

    // ---- for the API
    // The dynamic mesh handed out by GetDynamicMesh: a new batch, with the overrides given.
    void Begin(VertexFormat_t f, Mesh* vo, Mesh* io)
    {
        // The engine's world batches (BeginBatch/BindBatch, gl_rsurf.cpp) pass this dynamic mesh as
        // its own index override: its indices, built for the batch, are kept (the reference points
        // the dynamic mesh at the index data it already holds); only the vertex side starts over.
        bool ownIndices = io == this;
        vertexOverride = vo; indexOverride = ownIndices ? nullptr : io;
        SetFormat(vo ? vo->format : f);
        if (ownIndices) { vertexCount = 0; batchV = 0; drawn = false; }
        else NewBatch();
    }
    // Vertex and index buffer views of this draw; false when there is nothing to draw.
    bool Views(D3D12_VERTEX_BUFFER_VIEW& v, D3D12_INDEX_BUFFER_VIEW& i)
    {
        Mesh* vm = vertexOverride ? vertexOverride : this;
        Mesh* im = indexOverride ? indexOverride : this;
        if (!vm->Vertices(v)) return false;
        if (!im->Indices(i))
        {
            if (InRun() && t_run->hazard) return false;   // another thread's dynamic indices: the slice is not kept
            i = D3D12_INDEX_BUFFER_VIEW{};
        }
        return true;
    }
    bool Vertices(D3D12_VERTEX_BUFFER_VIEW& v)
    {
        if (!vertexCount || !stride) return false;
        if (dynamic)
        {
            if (SharedInRun()) return SharedBatch(batchV, v, vertexCount * stride, stride);
            FreshBatch();
            if (!batchV) batchV = UploadTemp(vtx.data(), uint64_t(vertexCount) * stride, 16).va;
            v = { batchV, UINT(vertexCount * stride), UINT(stride) };
            return true;
        }
        Sync();
        v = { pooled.block ? VertexBufferVa() + pooled.offset : gpuV.Address(), UINT(pooled.block ? pooled.bytes : gpuV.size), UINT(stride) };
        return true;
    }
    // Where the buffer holding a static mesh's vertices starts: the pool block's, the shared buffer's or its own.
    D3D12_GPU_VIRTUAL_ADDRESS VertexBufferVa() const { return (pooled.block ? pooled.block->buffer : gpuV).res->GetGPUVirtualAddress(); }
    bool Indices(D3D12_INDEX_BUFFER_VIEW& i)
    {
        if (!indexCount) return false;
        if (dynamic)
        {
            if (SharedInRun())
            {
                if (!BatchCurrent() || !batchI) return RunHazard("a shared dynamic mesh uploaded"), false;
                i = { batchI, UINT(indexCount * 2), DXGI_FORMAT_R16_UINT };
                return true;
            }
            FreshBatch();
            if (!batchI) batchI = UploadTemp(idx.data(), uint64_t(indexCount) * 2, 16).va;
            i = { batchI, UINT(indexCount * 2), DXGI_FORMAT_R16_UINT };
            return true;
        }
        Sync();
        i = { gpuI.Address(), UINT(gpuI.size), DXGI_FORMAT_R16_UINT };
        return true;
    }
    // Static data written since the last draw goes to the GPU. Nothing writes a static mesh while a parallel run lasts, so the first of
    // its threads that draws the mesh uploads it, on the frame's list, for all of them.
    void Sync()
    {
        if (!dirtyV.load(std::memory_order_acquire) && !dirtyI.load(std::memory_order_acquire)) return;
        if (!InRun()) return Upload();
        HomeWork work;
        Upload();
    }

    static ID3D12Device* s_dev;
    static Retire* s_retire;
    static ColorPool* s_colorPool;
    static MeshHeap* s_heap;
    static const Frame* s_frame;                    // its Pending(): what the work being recorded signals (a submit within the frame moves it on)
    static const uint64_t* s_uploadEpoch;           // changes when upload memory starts over: a batch made before is gone

    // A parallel run's thread changes only its own API's meshes; the others it reads.
    bool SharedInRun() const { return InRun() && this != t_run->ownMeshes[0] && this != t_run->ownMeshes[1]; }
    // The stream settings of this draw: on a run's thread the studio draw's own, kept off the shared mesh.
    int DrawBaseVertex() const { return InRun() && t_run->streams.mesh == this ? t_run->streams.baseVertex : baseVertex; }
    int DrawVertexIdBase() const { return InRun() && t_run->streams.mesh == this ? t_run->streams.vertexIdBase : vertexIdBase; }
    Mesh* DrawColorMesh() const { return InRun() && t_run->streams.mesh == this ? t_run->streams.colorMesh : colorMesh; }
    int DrawColorOffset() const { return InRun() && t_run->streams.mesh == this ? t_run->streams.colorOffset : colorOffset; }
    MeshStreamOverride& RunStreams()
    {
        MeshStreamOverride& o = t_run->streams;
        if (o.mesh != this) o = { this, baseVertex, vertexIdBase, colorMesh, colorOffset };
        return o;
    }

private:
    void Upload()
    {
        if (dirtyV.load(std::memory_order_relaxed) && !vtx.empty())
        {
            const uint64_t need = Stream::Align(uint64_t(vertexCount) * stride, 16);
            const bool inPool = InColorPool(need);
            // a new buffer is filled whole (it was made empty); else only the changed range
            if (inPool ? s_colorPool->Grow(pooled, need, *s_frame) : Grow(gpuV, need)) { dirtyV0 = 0; dirtyV1 = uint32_t((std::min<uint64_t>)(need, vtx.size())); }
            if (dirtyV1 > dirtyV0) UploadToBuffer(inPool ? pooled.block->buffer : gpuV, pooled.offset + dirtyV0, vtx.data() + dirtyV0, dirtyV1 - dirtyV0);
            dirtyV0 = ~0u; dirtyV1 = 0;
            dirtyV.store(false, std::memory_order_release);
        }
        if (dirtyI.load(std::memory_order_relaxed) && !idx.empty())
        {
            const uint64_t need = Stream::Align(uint64_t(indexCount) * 2, 16);
            if (Grow(gpuI, need)) { dirtyI0 = 0; dirtyI1 = uint32_t((std::min<uint64_t>)(need, idx.size())); }
            if (dirtyI1 > dirtyI0) UploadToBuffer(gpuI, dirtyI0, idx.data() + dirtyI0, dirtyI1 - dirtyI0);
            dirtyI0 = ~0u; dirtyI1 = 0;
            dirtyI.store(false, std::memory_order_release);
        }
    }
    // A mesh keeps to where its vertices went first; one that outgrows the pool's ranges leaves it.
    bool InColorPool(uint64_t need)
    {
        const bool fits = stride == ColorPool::VertexBytes && need <= ColorPool::MaxRange;
        if (pooled.block && !fits) s_colorPool->Free(pooled, *s_frame);
        return pooled.block || (fits && s_colorPool->enabled && !gpuV.res);
    }

    uint64_t batchEpoch = 0;
    bool BatchCurrent() const { return batchEpoch == *s_uploadEpoch; }
    // Another thread's dynamic batch: drawn only while it is in upload memory already.
    bool SharedBatch(D3D12_GPU_VIRTUAL_ADDRESS va, D3D12_VERTEX_BUFFER_VIEW& v, int bytes, int vertexStride)
    {
        if (!BatchCurrent() || !va) return RunHazard("a shared dynamic mesh uploaded"), false;
        v = { va, UINT(bytes), UINT(vertexStride) };
        return true;
    }
    void FreshBatch() { if (batchEpoch != *s_uploadEpoch) { batchEpoch = *s_uploadEpoch; batchV = batchI = 0; } }
    void NewBatch()
    {
        vertexCount = 0; indexCount = 0; batchV = batchI = 0; drawn = false;
    }
    bool LockIndices(int n, int first, IndexDesc_t& desc)
    {
        if (n <= 0)
        {
            desc.m_pIndices = ScratchIndices(); desc.m_nIndexSize = 0; desc.m_nFirstIndex = 0; desc.m_nOffset = 0;
            return false;
        }
        size_t need = size_t(first + n) * 2;
        if (idx.size() < need) idx.resize(need);
        desc.m_pIndices = reinterpret_cast<unsigned short*>(idx.data()) + first;
        desc.m_nIndexSize = 1;
        desc.m_nFirstIndex = uint32_t(first);
        desc.m_nOffset = uint32_t(first * 2);
        lockFirstI = first; lockedI = true;
        return true;
    }
    void MarkV(uint32_t a, uint32_t b) { dirtyV = true; dirtyV0 = (std::min)(dirtyV0, a); dirtyV1 = (std::max)(dirtyV1, b); }
    void MarkI(uint32_t a, uint32_t b) { dirtyI = true; dirtyI0 = (std::min)(dirtyI0, a); dirtyI1 = (std::max)(dirtyI1, b); }
    static unsigned short* ScratchIndices() { static unsigned short s[8]; return s; }
    // A buffer of at least `need` bytes; true when it was (re)made and must be filled whole.
    static bool Grow(GpuBuffer& b, uint64_t need)
    {
        if (b.res && b.size >= need) return false;
        s_retire->Add(std::move(b), s_frame->Pending());
        b.res = s_heap->Take(need, b.range);
        if (b.res) b.size = need;
        else MakeMeshBuffer(s_dev, b, need);
        return true;
    }
    void DrawLists(const CPrimList* lists, int n)
    {
        if (!SharedInRun()) drawn = true;
        if (n <= 0) return;
        ApiDrawMesh(DrawCall{ this, lists, n });
    }
};
inline ID3D12Device* Mesh::s_dev = nullptr;
inline Retire* Mesh::s_retire = nullptr;
inline ColorPool* Mesh::s_colorPool = nullptr;
inline MeshHeap* Mesh::s_heap = nullptr;
inline const Frame* Mesh::s_frame = nullptr;
inline const uint64_t* Mesh::s_uploadEpoch = nullptr;
}  // namespace sa12
