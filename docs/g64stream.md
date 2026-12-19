# g64stream.dll

The asynchronous asset streaming that the file system, the data cache and, later, the renderer share. Source: `gthruster64/native/stream/`;
the public ABI is `stream/g64stream.h`, the loader is `stream/g64stream_client.h` (`G64StreamLoad(anchor)`: the image already in the process, else
`g64stream.dll` next to the calling module or in the folder above it). Build and test: `native\build-stream.cmd` (needs no game files).

## 1. What it does

One request goes through `queued -> resolved and allocated -> read -> decode -> done`.

* **Priorities.** The order is the class (`G64Priority`: FRAME, LOAD, STREAM), then `rank` (higher first), then submission order. At most 32 reads are
  under way at once (`kMaxRunning`): without that cap an urgent read waited behind thousands of reads the OS already had (175 ms in the test).
* **Cancellation.** A queued request finishes at once as ABORTED; a running read is cancelled (overlapped backend) or flagged (ring backend). Decode
  and Done run exactly once for every request, whatever became of it, so an owner can always free its state in them.
* **Completion to a job.** `Decode` runs as a job on `gthruster64_core.dll` in its own class (`decodeCls`), then `Done` runs. With no core the decode runs
  on the completing thread. `SYNC` requests run on the calling thread, stages included.
* **Wait.** A request no worker has started runs on the calling thread; while waiting for its decode the caller runs core jobs of its class or more urgent.
* **Groups.** `WaitAll`, `CancelAll`, `Suspend` and `Resume` act on the requests that share a `group` pointer (null: all).
* **Names.** A request names a file by path through a `G64StreamResolver` (the file system's search paths and packs stay in the file system; ours serves
  one as `QueryInterface("G64StreamResolver001")`), or by an open `G64StreamFile` (`OpenFile`).
* **Buffers.** `AllocBuffer`/`FreeBuffer` (4096 aligned). Every DLL here links the static runtime, so a buffer is freed by the DLL that allocated it.
* **Backends.** Overlapped `ReadFile` on a completion port (default, every Windows). IoRing (Windows 11; the functions are looked up at run time, so the
  DLL loads on Windows 10) with `G64_STREAM_BACKEND=ioring`.

## 2. Users

* `filesystem_stdio.dll` (`fs/async.cpp`): the stock `AsyncRead*` slots are an adapter over the stream (class LOAD, group = the file system object, the
  engine's priority as rank). fstest's replays are byte for byte unchanged.
* `datacache.dll` (`dc/stream_client.h`, `dc/loaders.cpp`): every model read is a stream request with `decodeEntry` as its decode stage (class FRAME and
  rank 2 when the caller waits for it, else LOAD). Header, side-file and error-model reads are blocking `SYNC` requests.

## 3. Adopting it in the renderer (texture and material streaming)

```cpp
const G64Stream* stream = G64StreamLoad(&someFunctionOfThisModule);
G64StreamFile* vtf = stream->OpenFile(path);                  // once per texture file; shared by every request on it

G64StreamReadDesc read = {};
read.size = sizeof read;
read.file = vtf;                                              // the engine takes its own reference
read.offset = mipOffset;  read.bytes = mipBytes;
read.dest = stagingMemory;                                    // or Alloc; with neither the request owns the buffer
read.cls = G64_STREAM;    read.rank = priorityFromDistance;
read.Decode = &buildMip;  read.decodeCls = G64_STREAM;        // a core worker: unpack, swizzle, copy to an upload buffer
read.Done = &queueUpload; read.group = &textureSet;  read.ctx = texture;
G64StreamRequest* request = nullptr;
stream->SubmitRead(&read, &request);                          // release `request` when the texture no longer needs the handle
```

When the texture becomes visible, `SetPriority(request, G64_LOAD, rank)` moves it up while it is still queued; a texture that left the view is
`Cancel`led. `Done` still runs (with ABORTED), so its state is freed there. A map change `Suspend`s or `CancelAll`s the group.

## 4. Measurements

Machine under test: the development PC, files in the OS cache (the test writes its own files into TMP); one run each.

| | overlapped (default) | IoRing |
|---|---|---|
| latency, 1 request, 4 KiB: median / p99 | 14-18 us / 36-38 us | 24 us / 54 us |
| latency, 1 request, 1 MiB: median / p99 | 308-329 us / 478-492 us | 355 us / 548 us |
| 64 in flight, 4 KiB | 249-258k req/s, 972-1008 MiB/s | 141k req/s, 549 MiB/s |
| 64 in flight, 64 KiB | 122-128k req/s, 7611-7971 MiB/s | 44k req/s, 2748 MiB/s |
| 64 in flight, 1 MiB | 8.6-8.9k req/s, 8627-8882 MiB/s | 4.6k req/s, 4588 MiB/s |
| urgent FRAME read behind 3000 queued 256 KiB STREAM reads | about 1 ms | about 20 ms |
| stress, 6 threads, submit/cancel/priority mix | 36000 requests in 0.52 s, reads in flight peak 32 | same, 0 failures |

IoRing is slower than overlapped I/O on files the OS has cached: a read that is already in memory completes inline in `ReadFile` and the ring adds a
thread hop and a kernel submit. It is kept as an option, not the default, until a cold-disk measurement shows otherwise (not done: cold reads need the
cache flushed, which this test does not do).

## 5. Limits

* Cancelling a read on the ring backend only sets a flag: the read runs to its end and the request ends with its result (OK when the read succeeded); a caller's `dest` is written until then.
* A request is at most 2 GiB less one.
* `Wait` takes a request no worker has started and runs it on the calling thread, so a waiter can run before queued requests of the same rank.
* `filesystem_stdio.dll` needs `g64stream.dll` next to it or in the folder above; without it no file I/O works (the DLL says so once).
