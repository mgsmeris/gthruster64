// The exported table of g64stream.dll (g64stream.h): thin C adapters over the engine.
#include "engine.h"

namespace {

using g64stream::Engine;
using g64stream::File;
using g64stream::Request;

Request& asRequest(G64StreamRequest* request) { return *reinterpret_cast<Request*>(request); }
const File& asFile(const G64StreamFile* file) { return *reinterpret_cast<const File*>(file); }

G64StreamFile* openFile(const char* path) { return reinterpret_cast<G64StreamFile*>(Engine::openFile(path, g64stream::kShareAll)); }
G64StreamFile* openFileShared(const char* path, uint32_t shareMode) { return reinterpret_cast<G64StreamFile*>(Engine::openFile(path, shareMode)); }
void addRefFile(G64StreamFile* file) { Engine::addRefFile(reinterpret_cast<File*>(file)); }
void releaseFile(G64StreamFile* file) { Engine::releaseFile(reinterpret_cast<File*>(file)); }
uint64_t fileSize(const G64StreamFile* file) { return asFile(file).size; }
size_t readAt(const G64StreamFile* file, uint64_t offset, void* destination, size_t length) {
    return Engine::readAt(asFile(file), offset, destination, length);
}

int submitRead(const G64StreamReadDesc* desc, G64StreamRequest** request) {
    if (!desc) return G64_STREAM_FAILED;
    return Engine::get().submitRead(*desc, request);
}

int submitTask(const G64StreamTaskDesc* desc, G64StreamRequest** request) {
    if (!desc) return G64_STREAM_FAILED;
    return Engine::get().submitTask(*desc, request);
}

int status(G64StreamRequest* request) { return asRequest(request).status(); }

int result(G64StreamRequest* request, void** data, uint64_t* bytes) { return asRequest(request).result(data, bytes); }

int wait(G64StreamRequest* request, G64Priority help) { return Engine::get().wait(asRequest(request), help); }
void cancel(G64StreamRequest* request) { Engine::get().cancel(asRequest(request)); }
void setPriority(G64StreamRequest* request, G64Priority cls, int rank) { Engine::get().setPriority(asRequest(request), cls, rank); }
void addRef(G64StreamRequest* request) { asRequest(request).addRef(); }
void release(G64StreamRequest* request) { asRequest(request).release(); }

void waitAll(void* group, G64Priority cls, int rank) { Engine::get().waitAll(group, cls, rank); }
void cancelAll(void* group) { Engine::get().cancelAll(group); }
void suspend(void* group) { Engine::get().suspend(group); }
void resume(void* group) { Engine::get().resume(group); }

void* allocBuffer(size_t bytes) { return Engine::allocateBuffer(bytes); }
void freeBuffer(void* buffer) { Engine::freeBuffer(buffer); }

void getStats(G64StreamStats* stats) {
    if (stats) Engine::get().stats(*stats);
}

const G64Stream kTable = {
    sizeof(G64Stream),
    openFile, addRefFile, releaseFile, fileSize, readAt,
    submitRead, submitTask, status, result, wait, cancel, setPriority, addRef, release,
    waitAll, cancelAll, suspend, resume,
    allocBuffer, freeBuffer,
    getStats,
    openFileShared,
};

}   // namespace

extern "C" __declspec(dllexport) const G64Stream* G64StreamGet() { return &kTable; }
