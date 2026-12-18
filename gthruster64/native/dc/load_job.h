// One load in flight (docs/datacache-rewrite.md 2.3): a read through the file system, its decode on a worker and the
// finish step on the game thread; or, for a collision set of a model with includes, the walk over the included models.
// Private to the model cache's implementation files.
#pragma once
#include "mdl_cache.h"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace g64dc {

struct LoadJob {
    MdlCache* cache = nullptr;
    MdlHandle handle = kInvalidMdlHandle;
    DataType type = DataType::StudioHdr;
    int blockIndex = 0;
    std::string path;
    std::string modelName;
    int offset = 0;
    int bytes = 0;
    G64Priority priority = G64_LOAD;   // the job class of the decode
    int readPriority = 1;              // the file system's request priority (2 for a caller that waits)
    int32_t checksum = 0;
    int rootLod = 0;
    bool withTangents = false;

    std::atomic<int> arrivals{0};   // 1: the callback ran, 2: the control is stored too; the second one decodes
    std::atomic<bool> submitted{false};   // the decode is queued (or has run): `done` is meaningful from here on
    std::atomic<bool> cancelled{false};
    bool abandoned = false;   // given up while the read never called back: the file system may still call into it
    FsControl control = nullptr;
    G64Counter done = {};

    std::vector<uint8_t> result;
    bool ok = false;

    // A hardware mesh built by the studio renderer's extension: the build, the block it fills and the jobs it started.
    ext::ModelBuild* build = nullptr;
    std::unique_ptr<Block> building;
    G64Counter buildDone = {};
    bool builtOk = false;

    // The walk over included models for a collision set (no file): which one is next, which one it waits for, which one it shares.
    bool chain = false;
    std::vector<MdlHandle> includes;
    size_t chainIndex = 0;
    MdlHandle waitingOn = kInvalidMdlHandle;
    MdlHandle shareFrom = kInvalidMdlHandle;
};

}   // namespace g64dc
