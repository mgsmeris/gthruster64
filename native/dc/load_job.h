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

constexpr int kWantedFrames = 2;   // a mesh a getter missed in this frame or the one before is waited for by something on screen

struct LoadJob {
    MdlCache* cache = nullptr;
    MdlHandle handle = kInvalidMdlHandle;
    DataType type = DataType::StudioHdr;
    int blockIndex = 0;
    std::string path;
    std::string modelName;
    int offset = 0;
    int bytes = 0;
    G64Priority priority = G64_LOAD;   // the class of the read and of its decode
    int rank = 1;                      // the read's rank within its class (2 for a caller that waits)
    int32_t checksum = 0;
    int rootLod = 0;
    bool withTangents = false;

    std::atomic<bool> cancelled{false};
    G64StreamRequest* request = nullptr;   // the read and its decode; released with the job

    std::vector<uint8_t> result;
    bool ok = false;

    // A hardware mesh built by the studio renderer's extension: the build, the block it fills and the jobs it started.
    ext::ModelBuild* build = nullptr;
    std::unique_ptr<Block> building;
    G64Counter buildDone = {};
    int buildFrame = 0;                    // the frame the build was started in
    int wantedFrame = -kWantedFrames;      // the frame the hardware getter last answered null for this mesh; the builds of those go first
    bool builtOk = false;

    // The walk over included models for a collision set (no file): which one is next, which one it waits for, which one it shares.
    bool chain = false;
    std::vector<MdlHandle> includes;
    size_t chainIndex = 0;
    MdlHandle waitingOn = kInvalidMdlHandle;
    MdlHandle shareFrom = kInvalidMdlHandle;
};

}   // namespace g64dc
