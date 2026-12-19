// The queued loader as the stock DLL runs it on PC: BeginMapLoading is its shared "return false" stub (slot 7,
// docs/gmod-filesystem.md 2.5), so a map load never batches, IsBatching and IsDynamic stay false, and the engine and
// datacache take their direct paths. What still arrives is done at once: a job is read and handed to its callback on the
// calling thread, a dynamic resource's callback and a queued functor run immediately.
#include "queued_loader.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>

#include "async.h"
#include "file.h"
#include "file_system.h"

namespace g64fs {
namespace {

// filesystem/IQueuedLoader.h
enum LoaderError { kLoaderNone = 0, kLoaderFileOpen = -1, kLoaderReading = -2 };
enum ResourcePreload { kPreloadCount = 7 };
using LoaderCallback = void (*)(void* context, void* context2, const void* data, int size, int error);
using DynamicCallback = void (*)(const char* name, void* context, void* context2);
using AppFactory = void* (*)(const char* name, int* returnCode);

struct LoaderJob {   // LoaderJob_t
    const char* filename;
    const char* pathId;
    LoaderCallback callback;
    void* context;
    void* context2;
    void* targetData;
    int bytesToRead;
    unsigned startOffset;
    int priority;
    bool persistTargetData;
};

class ResourcePreloader {   // IResourcePreload
public:
    virtual bool CreateResource(const char* name) = 0;
    virtual void PurgeUnreferencedResources() = 0;
    virtual void OnEndMapLoading(bool abort) = 0;
    virtual void PurgeAll() = 0;
};

class Functor {   // CFunctor: IRefCounted (AddRef, Release), then operator()
public:
    virtual int AddRef() = 0;
    virtual int Release() = 0;
    virtual void Run() = 0;
};

constexpr int kInitOk = 1;   // INIT_OK

// The declarations follow IQueuedLoader's order, the two ClaimAnonymousJob overloads included, so the compiler lays the
// table out as it did for the stock DLL.
class QueuedLoader {
public:
    explicit QueuedLoader(const FileSystem& files) : files_(files) {}

    // IAppSystem
    virtual bool Connect(AppFactory) { return true; }
    virtual void Disconnect() {}
    virtual void* QueryInterface(const char*) { return nullptr; }
    virtual int Init() { return kInitOk; }
    virtual void Shutdown() {}

    virtual void InstallLoader(int type, ResourcePreloader* loader) {
        if (type >= 0 && type < kPreloadCount) loaders_[type] = loader;
    }
    virtual void InstallProgress(void*) {}
    virtual bool BeginMapLoading(const char*, bool, bool) { return false; }
    virtual void EndMapLoading(bool) {}
    virtual bool AddJob(const LoaderJob* job) {
        if (!job || !job->filename) return false;
        run(*job);
        return true;
    }
    virtual void AddMapResource(const char*) {}
    virtual void DynamicLoadMapResource(const char* name, DynamicCallback callback, void* context, void* context2) {
        if (callback) callback(name, context, context2);
    }
    // The caller hands over its reference (CreateFunctor's), as the stock queue releases each functor after running it.
    virtual void QueueDynamicLoadFunctor(Functor* functor) {
        if (!functor) return;
        functor->Run();
        functor->Release();
    }
    virtual bool CompleteDynamicLoad() { return false; }
    // Anonymous jobs come only from a batched map load, which never happens here.
    virtual bool ClaimAnonymousJob(const char*, LoaderCallback, void*, void*) { return false; }
    virtual bool ClaimAnonymousJob(const char*, void** data, int* size, int* error) {
        if (data) *data = nullptr;
        if (size) *size = 0;
        if (error) *error = kLoaderFileOpen;
        return false;
    }
    virtual bool IsMapLoading() const { return false; }
    virtual bool IsSameMapLoading() const { return false; }
    virtual bool IsFinished() const { return true; }
    virtual bool IsBatching() const { return false; }
    virtual bool IsDynamic() const { return false; }
    virtual int GetSpewDetail() const { return 0; }
    virtual void PurgeAll() {
        for (ResourcePreloader* loader : loaders_)
            if (loader) loader->PurgeAll();
    }

private:
    // Reads the job's range into its target buffer, or into a read buffer that the callback borrows (or keeps, with
    // persistTargetData: it is freed through FreeOptimalReadBuffer, the same allocator).
    void run(const LoaderJob& job) {
        const std::unique_ptr<FileObject> file = files_.open(job.filename, "rb", job.pathId);
        if (!file) {
            if (job.callback) job.callback(job.context, job.context2, nullptr, 0, kLoaderFileOpen);
            return;
        }
        const uint32_t fileSize = file->size();
        const uint32_t start = (std::min)(job.startOffset, fileSize);
        uint32_t bytes = fileSize - start;
        if (job.bytesToRead > 0) bytes = (std::min)(bytes, static_cast<uint32_t>(job.bytesToRead));
        void* const buffer = job.targetData ? job.targetData : allocateReadBuffer(bytes ? bytes : 1);
        if (!buffer) {
            if (job.callback) job.callback(job.context, job.context2, nullptr, 0, kLoaderReading);
            return;
        }
        file->seek(static_cast<int>(start), SeekOrigin::Head);
        const int read = bytes ? file->read(buffer, static_cast<int>(bytes)) : 0;
        const bool complete = read == static_cast<int>(bytes);
        if (job.callback) job.callback(job.context, job.context2, buffer, complete ? read : 0, complete ? kLoaderNone : kLoaderReading);
        if (!job.targetData && !(job.persistTargetData && complete)) freeReadBuffer(buffer);
    }

    const FileSystem& files_;
    ResourcePreloader* loaders_[kPreloadCount] = {};
};

}   // namespace

void* queuedLoaderInterface(const FileSystem& files) {
    static QueuedLoader* const loader = new QueuedLoader(files);   // lives as long as the file system, until the process ends
    return loader;
}

}   // namespace g64fs
