// Tests of the upload blocks made ahead (upload_blocks.h). Included by sa12test.cpp.
#include "upload_blocks.h"

extern "C" ID3D12Device* Sa12Device();

static bool SparesReady(const sa12::SpareUploadBlocks& spares)
{
    for (int i = 0; i < 500 && spares.Ready() < sa12::SpareUploadBlocks::Kept; i++) Sleep(10);
    return spares.Ready() == sa12::SpareUploadBlocks::Kept;
}

static void UploadBlockTests()
{
    printf("upload blocks\n");
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    const auto ms = [&](auto&& work)
    {
        LARGE_INTEGER begin, end;
        QueryPerformanceCounter(&begin);
        work();
        QueryPerformanceCounter(&end);
        return double(end.QuadPart - begin.QuadPart) * 1000.0 / double(frequency.QuadPart);
    };
    ID3D12Device* const dev = Sa12Device();
    sa12::SpareUploadBlocks spares;
    sa12::UploadBlock block, other;
    Check(!spares.Take(block), "without a device there is no spare block");
    spares.Start(dev);
    Check(SparesReady(spares), "blocks are made ahead");

    bool taken = false;
    const double ready = ms([&] { taken = spares.Take(block); });
    const bool second = spares.Take(other);
    Check(taken && second && block.res != other.res && block.cpu && block.size == sa12::SpareUploadBlocks::BlockSize, "each is given once");
    if (taken) memset(block.cpu, 1, size_t(block.size));
    Check(SparesReady(spares), "and made up again");
    sa12::UploadBlock own;
    const double made = ms([&] { own.Make(dev, sa12::SpareUploadBlocks::BlockSize); });
    printf("  a block: %.3f ms from the spares, %.2f ms made at once\n", ready, made);

    spares.Take(other);     // a pool thread starts on another
    spares.Stop();
    Check(!spares.Take(other) && !spares.Ready(), "none after the device went");
}
