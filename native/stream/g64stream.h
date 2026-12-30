// g64stream.dll: the asynchronous asset streaming that the file system, the data cache and the renderer share.
//
// One process-wide engine reads files for prioritised requests, with the stages
//
//     queued  ->  resolved and allocated  ->  read  ->  decode (a job on gthruster64_core.dll)  ->  done callback
//
// A request names what it wants either by path, which the resolver of a file system turns into a file, a range and
// the bytes the pack keeps in memory (the file system's search paths and packs stay in the file system), or directly
// by an open stream file. The renderer's texture and material streaming adopts the same call: open the file once
// with OpenFile, then SubmitRead with `file`, the range, a destination, G64_STREAM for the class and a Decode that
// builds the texture on a core worker.
//
// Order: the class (G64Priority, urgent first), then `rank` (higher first), then the order of submission. The decode
// job gets its own class, so a frame's decode runs before the streaming of the next map.
//
// The DLL exports one function, G64StreamGet, that returns a table of plain C function pointers. A user loads the
// DLL by its full path (g64stream_client.h does it) and keeps the table. The table only grows at its end; `size`
// tells a newer user which entries an older DLL has.
//
// Threads: every call is safe from any thread. Done and Decode callbacks run on the engine's completion threads and on
// core workers; they must not block on work of lower urgency than their own class.
#pragma once
#include "../core/g64core.h"

#include <cstddef>
#include <cstdint>

extern "C" {

struct G64StreamFile;      // a file open for reading; shared by any number of requests, reference counted
struct G64StreamRequest;   // one read or task, reference counted; the caller of Submit owns one reference

enum G64StreamStatus : int
{
    G64_STREAM_QUEUED = 0,       // waiting for its turn
    G64_STREAM_RUNNING = 1,      // resolved and reading
    G64_STREAM_OK = 2,           // from here on the status is final
    G64_STREAM_ABORTED = 3,
    G64_STREAM_NOT_FOUND = 4,    // the resolver does not know the name, or its file cannot be opened
    G64_STREAM_READ_ERROR = 5,   // the read failed, or returned no bytes where the size promised some
    G64_STREAM_NO_MEMORY = 6,
    G64_STREAM_FAILED = 7        // anything else, including a request of 2 GiB or more
};

enum G64StreamFlags : uint32_t
{
    G64_STREAM_SYNC = 1u << 0,             // run on the calling thread; Decode and Done included, the call returns when they have
    G64_STREAM_KEEP_BUFFER = 1u << 1,      // a buffer the engine allocated is the caller's after an OK result (FreeBuffer)
    G64_STREAM_NULL_TERMINATE = 1u << 2,   // one more byte after the data, zero
    G64_STREAM_EXISTS_ONLY = 1u << 3       // resolve the name and read nothing
};

// What a resolver found for a name. The logical file has `size` bytes: the first `preloadBytes` are in memory at
// `preload`, the rest is in `file` from `fileOffset`, or, for a plain file the engine opens when there is something to
// read, in the file named `osPath`.
struct G64StreamSource
{
    G64StreamFile* file;        // borrowed from `keepAlive`
    uint64_t fileOffset;
    const void* preload;
    uint32_t preloadBytes;
    uint64_t size;
    const char* osPath;         // used when `file` is null and bytes are to be read; valid until ReleaseSource
    void* keepAlive;            // handed back to ReleaseSource when the request has finished; may be null
};

// A file system's lookup. The engine calls Resolve on a worker when the request's turn comes.
struct G64StreamResolver
{
    void* ctx;
    // With `existsOnly` the request reads nothing, so the resolver need not open or unpack anything.
    bool (*Resolve)(void* ctx, const char* path, const char* pathId, bool existsOnly, G64StreamSource* out);
    void (*ReleaseSource)(void* ctx, void* keepAlive);
};

typedef void (*G64StreamStage)(G64StreamRequest* request, void* ctx);

struct G64StreamReadDesc
{
    uint32_t size;                          // sizeof(G64StreamReadDesc)
    const G64StreamResolver* resolver;      // by name: needs `path`, `pathId` may be null
    const char* path;                       // copied
    const char* pathId;                     // copied
    G64StreamFile* file;                    // or by file: the engine takes a reference until the request has finished
    uint64_t offset;                        // into the logical file
    uint64_t bytes;                         // 0: up to the end; at most 2 GiB less one
    void* dest;                             // optional: the caller's buffer, room for the data and the terminator
    void* (*Alloc)(void* ctx, uint64_t bytes);   // optional: allocates the buffer once the size is known (terminator included)
    uint32_t flags;                         // G64StreamFlags
    G64Priority cls;
    int rank;
    G64StreamStage Decode;                  // optional: runs as a core job once the read has ended, whatever its status
    G64Priority decodeCls;
    G64StreamStage Done;                    // optional: after Decode, with the final status
    void* group;                            // opaque: WaitAll, CancelAll, Suspend and Resume act on one group
    void* ctx;
};

struct G64StreamTaskDesc
{
    uint32_t size;                          // sizeof(G64StreamTaskDesc)
    // Runs on a worker when the task's turn comes, with the bytes it moved in *bytes; returns the final status.
    int (*Run)(void* ctx, uint64_t* bytes);
    G64Priority cls;
    int rank;
    G64StreamStage Done;
    void* group;
    void* ctx;
    uint32_t flags;                         // G64_STREAM_SYNC only
};

enum G64StreamBackend : int
{
    G64_STREAM_BACKEND_OVERLAPPED = 0,   // overlapped ReadFile on one completion port
    G64_STREAM_BACKEND_IORING = 1        // reserved: the IoRing submission queue, which this DLL does not read with
};

struct G64StreamStats
{
    uint32_t size;
    int backend;                         // G64StreamBackend
    uint64_t submitted, finished, aborted, failed;
    uint64_t bytesRead;
    uint32_t queued;                     // waiting now
    uint32_t readsInFlight;
    uint32_t readsInFlightPeak;
    uint64_t started[G64_PRIORITIES];    // requests that left the queue, per class
    double queueWaitMs[G64_PRIORITIES];  // their time in the queue, summed
    double queueWaitMaxMs[G64_PRIORITIES];
};

struct G64Stream
{
    uint32_t size;                       // sizeof(G64Stream) of the DLL that filled it

    // ---- files
    // Opens `path` for reading; others may read, write, rename and delete it meanwhile. Null when it is not a readable file.
    G64StreamFile* (*OpenFile)(const char* path);
    void (*AddRefFile)(G64StreamFile* file);
    void (*ReleaseFile)(G64StreamFile* file);
    uint64_t (*FileSize)(const G64StreamFile* file);
    // Blocking positional read; returns the bytes read, fewer than `length` only at the end of the file or on an error.
    size_t (*ReadAt)(const G64StreamFile* file, uint64_t offset, void* destination, size_t length);

    // ---- requests
    // Queue the work. `*request`, when not null, receives the request and the caller owes one Release; with a null
    // `request` nobody keeps the request and it frees itself when done. The return value is the status right after the call:
    // QUEUED, the final status of a synchronous request, or the reason a request was refused (then there is no request).
    int (*SubmitRead)(const G64StreamReadDesc* desc, G64StreamRequest** request);
    int (*SubmitTask)(const G64StreamTaskDesc* desc, G64StreamRequest** request);
    int (*Status)(G64StreamRequest* request);
    // The status; on OK also the buffer and the bytes in it. The buffer belongs to the request until it is released,
    // unless the caller gave it (dest, Alloc) or took it (KEEP_BUFFER).
    int (*Result)(G64StreamRequest* request, void** data, uint64_t* bytes);
    // Returns when the request has finished: Decode and Done have returned. A request no worker has started runs on the calling
    // thread. While it waits for a decode job, the caller runs queued core jobs of class `help` or more urgent.
    int (*Wait)(G64StreamRequest* request, G64Priority help);
    // A queued request finishes at once as ABORTED (Done and Decode run on the calling thread); a running read is cancelled.
    // The reading of a request may still finish with OK if it was first. Cancel does not wait: a caller's `dest` must stay
    // valid until Wait returns or Done has run.
    void (*Cancel)(G64StreamRequest* request);
    // Moves a request that has not started; one that runs keeps going.
    void (*SetPriority)(G64StreamRequest* request, G64Priority cls, int rank);
    void (*AddRef)(G64StreamRequest* request);
    void (*Release)(G64StreamRequest* request);

    // ---- groups (`group` null: every request)
    // Waits for the requests of the group at least as urgent as (cls, rank): a lower class, or the same class and a rank of at least `rank`.
    void (*WaitAll)(void* group, G64Priority cls, int rank);
    void (*CancelAll)(void* group);
    // While suspended, the group's queued requests start no read; reads under way finish.
    void (*Suspend)(void* group);
    void (*Resume)(void* group);

    // ---- buffers: aligned for unbuffered reads, allocated and freed by this DLL
    void* (*AllocBuffer)(size_t bytes);
    void (*FreeBuffer)(void* buffer);

    // ---- information
    void (*GetStats)(G64StreamStats* stats);

    // ---- files, with the sharing named
    // OpenFile where `shareMode` (FILE_SHARE_* bits of Windows) says what others may do with the file while it is open; null
    // also when somebody has it open in a way those bits do not allow.
    G64StreamFile* (*OpenFileShared)(const char* path, uint32_t shareMode);
};

typedef const G64Stream* (*G64StreamGetFn)();

}  // extern "C"
