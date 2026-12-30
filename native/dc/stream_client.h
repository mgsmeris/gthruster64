// The data cache's reads: g64stream.dll, with the file lookup of our filesystem_stdio.dll (the resolver that the main
// file system object serves under G64StreamResolver001). The model loaders ask the stream for a file by name, with a class
// and a decode stage; the stream reads it and runs the decode as a core job.
#pragma once
#include "../fs/abi.h"
#include "../stream/g64stream_client.h"

#include <cstdint>
#include <vector>

namespace g64dc {

// One read: where, how urgent, and what runs when the bytes are here.
struct StreamRead {
    const char* path = nullptr;
    uint64_t offset = 0;
    uint64_t bytes = 0;                    // 0: the whole file
    uint32_t flags = 0;                    // G64StreamFlags
    G64Priority cls = G64_LOAD;
    int rank = 0;
    void* (*alloc)(void* ctx, uint64_t bytes) = nullptr;   // gives the buffer the file is read into, once its size is known
    G64StreamStage decode = nullptr;       // runs on a core worker (inline for a synchronous read)
    G64Priority decodeCls = G64_LOAD;
    void* ctx = nullptr;
};

class StreamClient {
public:
    // Loads the stream next to this DLL and asks the file system object for its resolver. False when either is missing
    // (a file system that is not ours has no resolver).
    bool attach(void* fileSystem) {
        api_ = fileSystem ? G64StreamLoad(reinterpret_cast<const void*>(&StreamClient::anchor)) : nullptr;
        resolver_ = api_ ? queryResolver(fileSystem) : nullptr;
        return resolver_ != nullptr;
    }
    void detach() { api_ = nullptr; resolver_ = nullptr; }
    // Cancels this client's requests and waits until each has finished (Decode and Done included).
    void cancelAll() {
        if (api_) api_->CancelAll(this);
    }
    bool attached() const { return resolver_ != nullptr; }
    const G64Stream& api() const { return *api_; }

    // Submits the read. `*request` receives the request (the caller owes a Release), or null when it was refused.
    int read(const StreamRead& spec, G64StreamRequest** request) const {
        G64StreamReadDesc desc = {};
        desc.size = sizeof desc;
        desc.resolver = resolver_;
        desc.path = spec.path;
        desc.pathId = "GAME";
        desc.offset = spec.offset;
        desc.bytes = spec.bytes;
        desc.Alloc = spec.alloc;
        desc.flags = spec.flags;
        desc.cls = spec.cls;
        desc.rank = spec.rank;
        desc.Decode = spec.decode;
        desc.decodeCls = spec.decodeCls;
        desc.group = const_cast<StreamClient*>(this);
        desc.ctx = spec.ctx;
        return api_->SubmitRead(&desc, request);
    }

private:
    static void anchor() {}

    static const G64StreamResolver* queryResolver(void* fileSystem) {
        using QueryInterface = void* (*)(void*, const char*);
        const auto query = reinterpret_cast<QueryInterface>((*reinterpret_cast<void***>(fileSystem))[g64fs::slot::QueryInterface]);
        return static_cast<const G64StreamResolver*>(query(fileSystem, g64fs::kStreamResolverName));
    }

    const G64Stream* api_ = nullptr;
    const G64StreamResolver* resolver_ = nullptr;
};

// A read the caller waits for, in one object: the bytes are valid until it is destroyed.
class BlockingRead {
public:
    BlockingRead(const StreamClient& client, const char* path, uint64_t offset, uint64_t bytes) : client_(client) {
        StreamRead spec;
        spec.path = path;
        spec.offset = offset;
        spec.bytes = bytes;
        spec.flags = G64_STREAM_SYNC;
        spec.cls = G64_FRAME;
        status_ = client.read(spec, &request_);
        if (status_ == G64_STREAM_OK) status_ = client.api().Result(request_, &data_, &size_);
    }
    BlockingRead(const BlockingRead&) = delete;
    BlockingRead& operator=(const BlockingRead&) = delete;
    ~BlockingRead() {
        if (request_) client_.api().Release(request_);
    }

    bool ok() const { return status_ == G64_STREAM_OK && data_ != nullptr; }
    const uint8_t* data() const { return static_cast<const uint8_t*>(data_); }
    size_t size() const { return static_cast<size_t>(size_); }

private:
    const StreamClient& client_;
    G64StreamRequest* request_ = nullptr;
    void* data_ = nullptr;
    uint64_t size_ = 0;
    int status_ = G64_STREAM_FAILED;
};

// A whole file read on the calling thread straight into `bytes`: the stream sizes the vector once it knows the file, so the
// vector is the only buffer the file ever lies in. False, with `bytes` empty, when there is no such file or nothing was read.
inline bool readWholeFile(const StreamClient& client, const char* path, std::vector<uint8_t>& bytes) {
    StreamRead spec;
    spec.path = path;
    spec.flags = G64_STREAM_SYNC;
    spec.cls = G64_FRAME;
    spec.alloc = [](void* target, uint64_t size) -> void* {
        auto& buffer = *static_cast<std::vector<uint8_t>*>(target);
        buffer.resize(static_cast<size_t>(size));
        return buffer.data();
    };
    spec.ctx = &bytes;
    G64StreamRequest* request = nullptr;
    int status = client.read(spec, &request);
    void* data = nullptr;
    uint64_t size = 0;
    if (status == G64_STREAM_OK) status = client.api().Result(request, &data, &size);
    if (request) client.api().Release(request);
    bytes.resize(status == G64_STREAM_OK ? static_cast<size_t>(size) : 0);
    return !bytes.empty();
}

}   // namespace g64dc
