// Tests and benchmark of static meshes in shared buffers (meshheap.h). Included by sa12test.cpp.

extern "C" void Sa12MeshHeap(uint64_t out[5]);     // MeshHeap::Numbers: chunks, usedBytes, ranges, made, released

// A static mesh of `quads` equal quads, all covering the 100x100 square that `fill` makes.
template <class Fill>
static IMesh* MakeQuadMesh(IShaderDevice* dev, int quads, Fill fill)
{
    IMesh* mesh = dev->CreateStaticMesh(g_testFormat, "mesh heap", nullptr);
    mesh->SetPrimitiveType(MATERIAL_TRIANGLES);
    MeshDesc_t md;
    mesh->LockMesh(quads * 4, quads * 6, md);
    fill(md, 4, 0.0f);
    for (int q = 1; q < quads; q++) memcpy(reinterpret_cast<uint8_t*>(md.m_pPosition) + size_t(q) * 4 * md.m_ActualVertexSize, md.m_pPosition, size_t(4) * md.m_ActualVertexSize);
    static const unsigned short corners[6] = { 0, 2, 1, 1, 2, 3 };
    for (int i = 0; i < quads * 6; i++) md.m_pIndices[i] = static_cast<unsigned short>(i / 6 * 4 + corners[i % 6]);
    mesh->UnlockMesh(quads * 4, quads * 6, md);
    return mesh;
}

// The first frame of a map: many static meshes drawn for the first time, then once more.
template <class Fill, class Setup>
static void MeshHeapBench(IShaderDevice* dev, Fill fill, Setup setup)
{
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    std::vector<IMesh*> meshes;
    for (int i = 0; i < 2000; i++) meshes.push_back(MakeQuadMesh(dev, 20 + i % 200, fill));
    for (int pass = 0; pass < 3; pass++)
    {
        setup();
        LARGE_INTEGER begin, end;
        QueryPerformanceCounter(&begin);
        for (IMesh* mesh : meshes) mesh->Draw(0, 6);
        QueryPerformanceCounter(&end);
        dev->Present();
        printf("  bench: 2,000 static meshes, draw %d: %.1f ms\n", pass + 1, double(end.QuadPart - begin.QuadPart) * 1000.0 / double(frequency.QuadPart));
    }
    for (IMesh* mesh : meshes) dev->DestroyStaticMesh(mesh);
}

// Ranges are given out, freed once the GPU is past them, and filled again without touching their neighbours.
template <class Fill, class Setup, class Counted>
static void MeshHeapTests(IShaderDevice* dev, Fill fill, Setup setup, Counted counted)
{
    char d[256];
    uint64_t before[5], full[5], half[5], after[5];
    for (int i = 0; i < 4; i++) dev->Present();
    Sa12MeshHeap(before);
    auto drawn = [&](IMesh* mesh)
    {
        setup();
        const int pixels = counted([&] { mesh->Draw(0, 6); });
        return pixels >= 9900 && pixels <= 10100;
    };
    std::vector<IMesh*> meshes;
    int wrong = 0;
    for (int i = 0; i < 40; i++) meshes.push_back(MakeQuadMesh(dev, 1 + i * 397, fill));     // up to 62,000 vertices: about 40 MB
    for (IMesh* mesh : meshes) wrong += !drawn(mesh);
    Sa12MeshHeap(full);
    for (size_t i = 0; i < meshes.size(); i += 2) { dev->DestroyStaticMesh(meshes[i]); meshes[i] = nullptr; }
    for (int i = 0; i < 4; i++) dev->Present();
    Sa12MeshHeap(half);
    for (size_t i = 0; i < meshes.size(); i += 2) meshes[i] = MakeQuadMesh(dev, 7 + int(i) * 211, fill);
    for (IMesh* mesh : meshes) wrong += !drawn(mesh);
    for (IMesh* mesh : meshes) wrong += !drawn(mesh);
    // more than MaxShared bytes of indices: a buffer of its own, beside its vertices in a shared one
    IMesh* large = dev->CreateStaticMesh(g_testFormat, "own buffer", nullptr);
    large->SetPrimitiveType(MATERIAL_TRIANGLES);
    const int indices = 1200000;
    MeshDesc_t md;
    large->LockMesh(4, indices, md);
    fill(md, 4, 0.0f);
    static const unsigned short corners[6] = { 0, 2, 1, 1, 2, 3 };
    for (int i = 0; i < indices; i++) md.m_pIndices[i] = corners[i % 6];
    large->UnlockMesh(4, indices, md);
    uint64_t withoutLarge[5], withLarge[5];
    Sa12MeshHeap(withoutLarge);
    const bool largeDrawn = drawn(large);
    Sa12MeshHeap(withLarge);
    Check(largeDrawn && withLarge[2] == withoutLarge[2] + 1, "a mesh too large for the shared buffers has a buffer of its own");
    dev->DestroyStaticMesh(large);
    for (IMesh* mesh : meshes) dev->DestroyStaticMesh(mesh);
    for (int i = 0; i < 4; i++) dev->Present();
    Sa12MeshHeap(after);
    snprintf(d, sizeof d, "%d of 120 draws wrong; ranges %llu, %llu, %llu, %llu; chunks %llu, %llu", wrong, (unsigned long long)before[2],
             (unsigned long long)full[2], (unsigned long long)half[2], (unsigned long long)after[2], (unsigned long long)full[0], (unsigned long long)after[0]);
    Check(!wrong && full[2] > before[2] && half[2] < full[2] && after[2] == before[2] && after[1] == before[1], "static meshes in shared buffers: filled, freed and filled again", d);
}
