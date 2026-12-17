// The file system calls the model loaders make, on the engine's VFileSystem022 object. Slots are those of
// fs/abi.h (docs/gmod-filesystem.md); the main interface is the only one used: the secondary interface's
// ReadFile takes a CUtlBuffer, which the loaders do not need.
//
// One call shape: AsyncReadMultiple with one request. A synchronous read (flag 5) is finished when the call
// returns; an asynchronous one (flag 1) delivers its buffer to AsyncGetResult after the callback ran.
#pragma once
#include "../fs/abi.h"

#include <cstdint>

namespace g64dc {

using FsControl = void*;   // FSAsyncControl_t
constexpr uintptr_t kInvalidAsyncFile = 0xFFFF;   // FS_INVALID_ASYNC_FILE

class FsClient {
public:
    void attach(void* fileSystem) { fs_ = fileSystem; }
    bool attached() const { return fs_ != nullptr; }

    // Starts a read of `bytes` bytes at `offset` (0, 0: the whole file). `callback` runs on the completing
    // thread with the request's context. Returns the control through `control`.
    g64fs::AsyncStatus read(const char* path, int offset, int bytes, bool synchronous, int priority, g64fs::AsyncCallback callback,
                            void* context, FsControl* control) const {
        g64fs::FileAsyncRequest request = {};
        request.fileName = path;
        request.offset = offset;
        request.bytes = bytes;
        request.callback = callback;
        request.context = context;
        request.priority = priority;
        request.flags = g64fs::kAsyncAllocNoFree | (synchronous ? g64fs::kAsyncSync : 0u);
        request.pathId = "GAME";
        request.specificFile = reinterpret_cast<void*>(kInvalidAsyncFile);   // no file hint: the stock file system looks any other value up
        return static_cast<g64fs::AsyncStatus>(call<int>(g64fs::slot::AsyncReadMultiple, &request, 1, control));
    }

    // The result of a finished read: its buffer (owned by the file system until freeBuffer) and size.
    g64fs::AsyncStatus result(FsControl control, void** data, int* size) const {
        return static_cast<g64fs::AsyncStatus>(call<int>(g64fs::slot::AsyncGetResult, control, data, size));
    }
    g64fs::AsyncStatus finish(FsControl control) const {
        return static_cast<g64fs::AsyncStatus>(call<int>(g64fs::slot::AsyncFinish, control, true));
    }
    void abort(FsControl control) const { call<int>(g64fs::slot::AsyncAbort, control); }
    void release(FsControl control) const { call<void>(g64fs::slot::AsyncRelease, control); }
    void freeBuffer(void* data) const { call<void>(g64fs::slot::FreeOptimalReadBuffer, data); }

private:
    template <class R, class... Args>
    R call(int slot, Args... args) const {
        using Fn = R (*)(void*, Args...);
        return reinterpret_cast<Fn>((*reinterpret_cast<void***>(fs_))[slot])(fs_, args...);
    }

    void* fs_ = nullptr;
};

}   // namespace g64dc
