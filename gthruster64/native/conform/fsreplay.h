// Replay engine: runs a recorded trace against any IFileSystem object (stock DLL, our DLL, a fake)
// and compares return values and output buffers with what was recorded.
// Only the slots covered by fstrace.h are run; records of other slots are counted and skipped.
//
// File handles and find handles in a trace are the values of the recording run. The replayer maps each
// one to the live handle returned by the same Open / FindFirst call and translates later uses. Handle
// values are never compared, only null against non-null.
#pragma once
#include "trace.h"
#include "fsslots.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace conform {

struct ReplayOpts {
    size_t maxDiffs = 20;      // lines kept in ReplayResult::lines; every difference is counted
    bool skipWrites = false;   // do not replay Write, WriteFile or Open for writing
};

struct ReplayResult {
    size_t records = 0;
    size_t replayed = 0;
    size_t skippedUncovered = 0;   // slot has no replay support
    size_t skippedOther = 0;       // writes with skipWrites, unmapped handles, custom allocators
    size_t diffs = 0;
    std::vector<std::string> lines;
};

namespace detail {

constexpr size_t kMaxShownChars = 70;
constexpr int kMaxOutputBytes = 1 << 28;   // upper bound for a replay output buffer
constexpr int kMaxOutputChars = 1 << 20;   // upper bound for a replay string buffer
constexpr size_t kStringSlack = 16;

inline std::string shorten(const std::string& text, size_t limit = kMaxShownChars) {
    std::string shown;
    for (char ch : text) {
        if (shown.size() >= limit) {
            shown += "...";
            break;
        }
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (byte < 32 || byte > 126) {
            char escaped[8];
            snprintf(escaped, sizeof escaped, "\\x%02x", byte);
            shown += escaped;
        } else {
            shown += ch;
        }
    }
    return shown;
}

class Replayer {
public:
    Replayer(void* fsMain, void* fsBase, const ReplayOpts& opts) : fsMain_(fsMain), fsBase_(fsBase), opts_(opts) {}

    ReplayResult run(const Trace& trace) {
        result_.records = trace.recs.size();
        for (const Rec& call : trace.recs) replayOne(call);
        return std::move(result_);
    }

private:
    void* fsMain_;
    void* fsBase_;
    ReplayOpts opts_;
    ReplayResult result_;
    std::unordered_map<int64_t, int64_t> liveHandles_;   // recorded handle -> live handle
    std::unordered_set<int64_t> unopenedHandles_;        // opens skipped because of skipWrites
    const Rec* current_ = nullptr;

    void addDiff(const char* field, const std::string& recorded, const std::string& actual) {
        ++result_.diffs;
        if (result_.lines.size() >= opts_.maxDiffs) return;
        char prefix[96];
        snprintf(prefix, sizeof prefix, "#%llu %s: ", static_cast<unsigned long long>(current_->seq), codeName(current_->code));
        result_.lines.push_back(std::string(prefix) + field + ": recorded " + recorded + ", got " + actual);
    }

    void expectInt(const char* field, int64_t recorded, int64_t actual) {
        if (recorded != actual) addDiff(field, std::to_string(recorded), std::to_string(actual));
    }

    static std::string describe(bool isNull, const std::string& text) {
        return isNull ? "NULL" : "\"" + shorten(text) + "\"";
    }

    void expectString(const char* field, bool recordedNull, const std::string& recorded, const char* actual) {
        const bool actualNull = actual == nullptr;
        if (recordedNull != actualNull || (!actualNull && recorded != actual))
            addDiff(field, describe(recordedNull, recorded), describe(actualNull, actual ? actual : ""));
    }

    void expectBytes(const char* field, bool recordedNull, const std::string& recorded, const void* actual, size_t actualLength) {
        if (recordedNull) {
            if (actual && actualLength) addDiff(field, "NULL", std::to_string(actualLength) + " bytes");
            return;
        }
        if (recorded.size() == actualLength && (actualLength == 0 || memcmp(recorded.data(), actual, actualLength) == 0)) return;
        const size_t comparable = std::min(recorded.size(), actualLength);
        size_t firstDifference = 0;
        while (firstDifference < comparable && recorded[firstDifference] == static_cast<const char*>(actual)[firstDifference]) ++firstDifference;
        addDiff(field, std::to_string(recorded.size()) + " bytes",
                std::to_string(actualLength) + " bytes, first difference at offset " + std::to_string(firstDifference));
    }

    // Translates a recorded handle; false means the call must be skipped.
    bool liveHandle(int64_t recorded, int64_t* live) {
        if (recorded == 0) {
            *live = 0;
            return true;
        }
        const auto found = liveHandles_.find(recorded);
        if (found != liveHandles_.end()) {
            *live = found->second;
            return true;
        }
        if (!unopenedHandles_.count(recorded))
            addDiff("handle", "opened earlier in the trace", "no live handle for " + std::to_string(recorded));
        ++result_.skippedOther;
        return false;
    }

    void bindHandle(int64_t recorded, int64_t live, bool recordedNonNull, bool liveNonNull) {
        if (recordedNonNull != liveNonNull)
            addDiff("handle", recordedNonNull ? "non-null" : "null", liveNonNull ? "non-null" : "null");
        if (recordedNonNull && liveNonNull) liveHandles_[recorded] = live;
    }

    static bool opensForWriting(const std::string& mode) { return mode.find_first_of("wa+") != std::string::npos; }

    void replayOne(const Rec& call) {
        current_ = &call;
        RecReader fields(call);
        const size_t skippedBefore = result_.skippedOther;
        const bool ran = call.iface() == IFACE_BASE ? replayBase(fields) : replayMain(fields);
        if (ran) ++result_.replayed;
        else if (result_.skippedOther == skippedBefore) ++result_.skippedUncovered;
        if (fields.malformed()) {
            ++result_.diffs;
            if (result_.lines.size() < opts_.maxDiffs)
                result_.lines.push_back("#" + std::to_string(call.seq) + " " + codeName(call.code) + ": malformed record");
        }
    }

    // Both replay functions return true when the call was made.
    bool replayBase(RecReader& call) {
        switch (call.rec.slot()) {
        case B_Read: return replayRead(call, fsBase_, B_Read, false);
        case B_Write: return replayWrite(call);
        case B_Open: return replayOpen(call);
        case B_Close: {
            const int64_t recorded = call.nextInt();
            int64_t live;
            if (!liveHandle(recorded, &live)) return false;
            vcall<void>(fsBase_, B_Close, reinterpret_cast<void*>(live));
            liveHandles_.erase(recorded);
            return true;
        }
        case B_Seek: {
            int64_t live;
            const int64_t recorded = call.nextInt();
            const int position = static_cast<int>(call.nextInt());
            const int origin = static_cast<int>(call.nextInt());
            if (!liveHandle(recorded, &live)) return false;
            vcall<void>(fsBase_, B_Seek, reinterpret_cast<void*>(live), position, origin);
            return true;
        }
        case B_Tell: return replayHandleQuery<unsigned>(call, B_Tell);
        case B_SizeHandle: return replayHandleQuery<unsigned>(call, B_SizeHandle);
        case B_SizeName: {
            bool nameNull, pathIdNull;
            const std::string name = call.nextString(&nameNull), pathId = call.nextString(&pathIdNull);
            const unsigned recorded = static_cast<unsigned>(call.nextInt());
            expectInt("ret", recorded, vcall<unsigned>(fsBase_, B_SizeName, nameNull ? nullptr : name.c_str(), pathIdNull ? nullptr : pathId.c_str()));
            return true;
        }
        case B_FileExists: {
            bool nameNull, pathIdNull;
            const std::string name = call.nextString(&nameNull), pathId = call.nextString(&pathIdNull);
            const bool recorded = call.nextInt() != 0;
            expectInt("ret", recorded, vcall<bool>(fsBase_, B_FileExists, nameNull ? nullptr : name.c_str(), pathIdNull ? nullptr : pathId.c_str()));
            return true;
        }
        case B_ReadFile: return replayReadFile(call);
        case B_WriteFile: return replayWriteFile(call);
        default: return false;
        }
    }

    // Record layout: handle, then the integer result.
    template <class Result>
    bool replayHandleQuery(RecReader& call, int slot) {
        int64_t live;
        const int64_t recorded = call.nextInt();
        const Result expected = static_cast<Result>(call.nextInt());
        if (!liveHandle(recorded, &live)) return false;
        expectInt("ret", expected, vcall<Result>(fsBase_, slot, reinterpret_cast<void*>(live)));
        return true;
    }

    // Read (base slot 0) and ReadEx (main slot 70) share the output check; ReadEx has a destination size first.
    bool replayRead(RecReader& call, void* fs, int slot, bool hasDestinationSize) {
        int64_t live;
        const int64_t recorded = call.nextInt();
        const int destinationSize = hasDestinationSize ? static_cast<int>(call.nextInt()) : 0;
        const int size = static_cast<int>(call.nextInt());
        const int expectedResult = static_cast<int>(call.nextInt());
        bool outputNull;
        const std::string expectedBytes = call.nextBytes(&outputNull);
        if (!liveHandle(recorded, &live)) return false;
        const int capacity = hasDestinationSize ? destinationSize : size;
        std::string output(static_cast<size_t>(clampLength(capacity, kMaxOutputBytes)) + 1, '\xCD');
        const int result = hasDestinationSize
            ? vcall<int>(fs, slot, static_cast<void*>(&output[0]), destinationSize, size, reinterpret_cast<void*>(live))
            : vcall<int>(fs, slot, static_cast<void*>(&output[0]), size, reinterpret_cast<void*>(live));
        expectInt("ret", expectedResult, result);
        expectBytes("data", outputNull, expectedBytes, output.data(), static_cast<size_t>(clampLength(result, capacity)));
        return true;
    }

    bool replayWrite(RecReader& call) {
        int64_t live;
        const int64_t recorded = call.nextInt();
        const int size = static_cast<int>(call.nextInt());
        bool inputNull;
        const std::string input = call.nextBytes(&inputNull);
        const int expectedResult = static_cast<int>(call.nextInt());
        if (opts_.skipWrites) {
            ++result_.skippedOther;
            return false;
        }
        if (!liveHandle(recorded, &live)) return false;
        const int result = vcall<int>(fsBase_, B_Write, inputNull ? nullptr : static_cast<const void*>(input.data()), size, reinterpret_cast<void*>(live));
        expectInt("ret", expectedResult, result);
        return true;
    }

    bool replayOpen(RecReader& call) {
        bool nameNull, modeNull, pathIdNull;
        const std::string name = call.nextString(&nameNull), mode = call.nextString(&modeNull), pathId = call.nextString(&pathIdNull);
        const int64_t recorded = call.nextInt();
        if (opts_.skipWrites && opensForWriting(mode)) {
            unopenedHandles_.insert(recorded);
            ++result_.skippedOther;
            return false;
        }
        void* live = vcall<void*>(fsBase_, B_Open, nameNull ? nullptr : name.c_str(), modeNull ? nullptr : mode.c_str(), pathIdNull ? nullptr : pathId.c_str());
        bindHandle(recorded, reinterpret_cast<int64_t>(live), recorded != 0, live != nullptr);
        return true;
    }

    bool replayReadFile(RecReader& call) {
        bool nameNull, pathNull, dataNull;
        const std::string name = call.nextString(&nameNull), path = call.nextString(&pathNull);
        const int maxBytes = static_cast<int>(call.nextInt());
        const int startingByte = static_cast<int>(call.nextInt());
        const bool hadCustomAllocator = call.nextInt() != 0;
        const int flags = static_cast<int>(call.nextInt());
        const int putBefore = static_cast<int>(call.nextInt());
        const bool expectedResult = call.nextInt() != 0;
        const int expectedPut = static_cast<int>(call.nextInt());
        const std::string expectedData = call.nextBytes(&dataNull);
        if (hadCustomAllocator) {
            ++result_.skippedOther;
            return false;
        }
        constexpr size_t kHeadroom = 4096;   // a longer read than recorded must show as a difference, not as a fault
        const size_t capacity = static_cast<size_t>(putBefore) + expectedData.size() + kHeadroom;
        std::vector<unsigned char> memory(capacity, 0);
        UtlBuf buffer = {};
        buffer.mem = memory.data();
        buffer.alloc = static_cast<int>(capacity);
        buffer.grow = kUtlMemoryExternal;
        buffer.put = putBefore;
        buffer.maxPut = kUtlMaxPutUnset;
        buffer.flags = static_cast<unsigned char>(flags);
        const bool result = vcall<bool>(fsBase_, B_ReadFile, nameNull ? nullptr : name.c_str(), pathNull ? nullptr : path.c_str(),
                                        &buffer, maxBytes, startingByte, static_cast<void*>(nullptr));
        expectInt("ret", expectedResult, result);
        expectInt("put", expectedPut, buffer.put);
        const int produced = std::min(std::max(buffer.put - putBefore, 0), static_cast<int>(capacity) - putBefore);
        expectBytes("data", dataNull, expectedData, memory.data() + putBefore, static_cast<size_t>(produced));
        return true;
    }

    bool replayWriteFile(RecReader& call) {
        bool nameNull, pathNull, dataNull;
        const std::string name = call.nextString(&nameNull), path = call.nextString(&pathNull);
        const int flags = static_cast<int>(call.nextInt());
        std::string content = call.nextBytes(&dataNull);
        const bool expectedResult = call.nextInt() != 0;
        if (opts_.skipWrites) {
            ++result_.skippedOther;
            return false;
        }
        UtlBuf buffer = {};
        buffer.mem = dataNull ? nullptr : reinterpret_cast<unsigned char*>(&content[0]);
        buffer.alloc = static_cast<int>(content.size());
        buffer.grow = kUtlMemoryExternal;
        buffer.put = static_cast<int>(content.size());
        buffer.maxPut = kUtlMaxPutUnset;
        buffer.flags = static_cast<unsigned char>(flags);
        const bool result = vcall<bool>(fsBase_, B_WriteFile, nameNull ? nullptr : name.c_str(), pathNull ? nullptr : path.c_str(), &buffer);
        expectInt("ret", expectedResult, result);
        return true;
    }

    bool replayMain(RecReader& call) {
        switch (call.rec.slot()) {
        case M_AddSearchPath: {
            bool pathNull, pathIdNull;
            const std::string path = call.nextString(&pathNull), pathId = call.nextString(&pathIdNull);
            const int addType = static_cast<int>(call.nextInt());
            vcall<void>(fsMain_, M_AddSearchPath, pathNull ? nullptr : path.c_str(), pathIdNull ? nullptr : pathId.c_str(), addType);
            return true;
        }
        case M_RemoveSearchPath: {
            bool pathNull, pathIdNull;
            const std::string path = call.nextString(&pathNull), pathId = call.nextString(&pathIdNull);
            const bool expected = call.nextInt() != 0;
            expectInt("ret", expected, vcall<bool>(fsMain_, M_RemoveSearchPath, pathNull ? nullptr : path.c_str(), pathIdNull ? nullptr : pathId.c_str()));
            return true;
        }
        case M_RelativePathToFullPath: return replayRelativePathToFullPath(call);
        case M_IsDirectory: {
            bool nameNull, pathIdNull;
            const std::string name = call.nextString(&nameNull), pathId = call.nextString(&pathIdNull);
            const bool expected = call.nextInt() != 0;
            expectInt("ret", expected, vcall<bool>(fsMain_, M_IsDirectory, nameNull ? nullptr : name.c_str(), pathIdNull ? nullptr : pathId.c_str()));
            return true;
        }
        case M_EndOfFile: {
            int64_t live;
            const int64_t recorded = call.nextInt();
            const bool expected = call.nextInt() != 0;
            if (!liveHandle(recorded, &live)) return false;
            expectInt("ret", expected, vcall<bool>(fsMain_, M_EndOfFile, reinterpret_cast<void*>(live)));
            return true;
        }
        case M_ReadLine: return replayReadLine(call);
        case M_FindFirst: return replayFindFirst(call, false);
        case M_FindFirstEx: return replayFindFirst(call, true);
        case M_FindNext: {
            int64_t live;
            const int64_t recorded = call.nextInt();
            bool resultNull;
            const std::string expected = call.nextString(&resultNull);
            if (!liveHandle(recorded, &live)) return false;
            expectString("ret", resultNull, expected, vcall<const char*>(fsMain_, M_FindNext, static_cast<FindHandle>(live)));
            return true;
        }
        case M_FindIsDirectory: {
            int64_t live;
            const int64_t recorded = call.nextInt();
            const bool expected = call.nextInt() != 0;
            if (!liveHandle(recorded, &live)) return false;
            expectInt("ret", expected, vcall<bool>(fsMain_, M_FindIsDirectory, static_cast<FindHandle>(live)));
            return true;
        }
        case M_FindClose: {
            int64_t live;
            const int64_t recorded = call.nextInt();
            if (!liveHandle(recorded, &live)) return false;
            vcall<void>(fsMain_, M_FindClose, static_cast<FindHandle>(live));
            liveHandles_.erase(recorded);
            return true;
        }
        case M_GetLocalPath: {
            bool nameNull, resultNull;
            const std::string name = call.nextString(&nameNull);
            const int maxLength = static_cast<int>(call.nextInt());
            const std::string expected = call.nextString(&resultNull);
            std::string destination = makeDestination(maxLength);
            expectString("ret", resultNull, expected, vcall<const char*>(fsMain_, M_GetLocalPath, nameNull ? nullptr : name.c_str(), &destination[0], maxLength));
            return true;
        }
        case M_FullPathToRelativePath: return replayFullPathToRelativePath(call, false);
        case M_FullPathToRelativePathEx: return replayFullPathToRelativePath(call, true);
        case M_OpenEx: return replayOpenEx(call);
        case M_ReadEx: return replayRead(call, fsMain_, M_ReadEx, true);
        case M_ReadFileEx: return replayReadFileEx(call);
        default: return false;
        }
    }

    static std::string makeDestination(int maxLength) {
        return std::string(static_cast<size_t>(clampLength(maxLength, kMaxOutputChars)) + kStringSlack, '\0');
    }

    bool replayRelativePathToFullPath(RecReader& call) {
        bool nameNull, pathIdNull, resultNull;
        const std::string name = call.nextString(&nameNull), pathId = call.nextString(&pathIdNull);
        const int maxLength = static_cast<int>(call.nextInt());
        const int filter = static_cast<int>(call.nextInt());
        const bool askedPathType = call.nextInt() != 0;
        const bool resultWasDestination = call.nextInt() != 0;
        const std::string expected = call.nextString(&resultNull);
        const unsigned expectedPathType = static_cast<unsigned>(call.nextInt());
        std::string destination = makeDestination(maxLength);
        unsigned pathType = 0;
        const char* result = vcall<const char*>(fsMain_, M_RelativePathToFullPath, nameNull ? nullptr : name.c_str(),
                                                pathIdNull ? nullptr : pathId.c_str(), &destination[0], maxLength, filter,
                                                askedPathType ? &pathType : static_cast<unsigned*>(nullptr));
        expectString("ret", resultNull, expected, result);
        expectInt("ret==dest", resultWasDestination, result == destination.data());
        if (askedPathType) expectInt("pathType", expectedPathType, pathType);
        return true;
    }

    bool replayReadLine(RecReader& call) {
        int64_t live;
        bool resultNull;
        const int maxChars = static_cast<int>(call.nextInt());
        const int64_t recorded = call.nextInt();
        const std::string expected = call.nextString(&resultNull);
        if (!liveHandle(recorded, &live)) return false;
        std::string output = makeDestination(maxChars);
        expectString("ret", resultNull, expected, vcall<char*>(fsMain_, M_ReadLine, &output[0], maxChars, reinterpret_cast<void*>(live)));
        return true;
    }

    bool replayFindFirst(RecReader& call, bool withPathId) {
        bool wildcardNull, pathIdNull = true, resultNull;
        const std::string wildcard = call.nextString(&wildcardNull);
        std::string pathId;
        if (withPathId) pathId = call.nextString(&pathIdNull);
        const std::string expected = call.nextString(&resultNull);
        const int64_t recordedHandle = call.nextInt();
        FindHandle handle = kInvalidFindHandle;
        const char* result = withPathId
            ? vcall<const char*>(fsMain_, M_FindFirstEx, wildcardNull ? nullptr : wildcard.c_str(), pathIdNull ? nullptr : pathId.c_str(), &handle)
            : vcall<const char*>(fsMain_, M_FindFirst, wildcardNull ? nullptr : wildcard.c_str(), &handle);
        expectString("ret", resultNull, expected, result);
        if (!resultNull && result) liveHandles_[recordedHandle] = handle;
        return true;
    }

    bool replayFullPathToRelativePath(RecReader& call, bool withPathId) {
        bool fullNull, pathIdNull = true, destinationNull;
        const std::string full = call.nextString(&fullNull);
        std::string pathId;
        if (withPathId) pathId = call.nextString(&pathIdNull);
        const int maxLength = static_cast<int>(call.nextInt());
        const bool expectedResult = call.nextInt() != 0;
        const std::string expectedDestination = call.nextString(&destinationNull);
        std::string destination = makeDestination(maxLength);
        const bool result = withPathId
            ? vcall<bool>(fsMain_, M_FullPathToRelativePathEx, fullNull ? nullptr : full.c_str(), pathIdNull ? nullptr : pathId.c_str(), &destination[0], maxLength)
            : vcall<bool>(fsMain_, M_FullPathToRelativePath, fullNull ? nullptr : full.c_str(), &destination[0], maxLength);
        expectInt("ret", expectedResult, result);
        if (result && !destinationNull) expectString("dest", false, expectedDestination, destination.c_str());
        return true;
    }

    bool replayOpenEx(RecReader& call) {
        bool nameNull, modeNull, pathIdNull, resolvedNull;
        const std::string name = call.nextString(&nameNull), mode = call.nextString(&modeNull);
        const unsigned flags = static_cast<unsigned>(call.nextInt());
        const std::string pathId = call.nextString(&pathIdNull);
        const bool askedResolvedName = call.nextInt() != 0;
        const int64_t recorded = call.nextInt();
        const std::string expectedResolved = call.nextString(&resolvedNull);
        if (opts_.skipWrites && opensForWriting(mode)) {
            unopenedHandles_.insert(recorded);
            ++result_.skippedOther;
            return false;
        }
        char* resolved = nullptr;
        void* live = vcall<void*>(fsMain_, M_OpenEx, nameNull ? nullptr : name.c_str(), modeNull ? nullptr : mode.c_str(), flags,
                                  pathIdNull ? nullptr : pathId.c_str(), askedResolvedName ? &resolved : static_cast<char**>(nullptr));
        bindHandle(recorded, reinterpret_cast<int64_t>(live), recorded != 0, live != nullptr);
        if (askedResolvedName) expectString("resolved", resolvedNull, expectedResolved, resolved);
        return true;
    }

    // The buffer comes from the target's allocator and is deliberately not freed here: with bOptimalAlloc it would need
    // FreeOptimalReadBuffer, and the harness runs short-lived.
    bool replayReadFileEx(RecReader& call) {
        bool nameNull, pathNull, dataNull;
        const std::string name = call.nextString(&nameNull), path = call.nextString(&pathNull);
        const bool nullTerminate = call.nextInt() != 0;
        const bool optimalAlloc = call.nextInt() != 0;
        const int maxBytes = static_cast<int>(call.nextInt());
        const int startingByte = static_cast<int>(call.nextInt());
        const bool hadCustomAllocator = call.nextInt() != 0;
        const int expectedResult = static_cast<int>(call.nextInt());
        const std::string expectedData = call.nextBytes(&dataNull);
        if (hadCustomAllocator) {
            ++result_.skippedOther;
            return false;
        }
        void* contents = nullptr;
        const int result = vcall<int>(fsMain_, M_ReadFileEx, nameNull ? nullptr : name.c_str(), pathNull ? nullptr : path.c_str(), &contents,
                                      nullTerminate, optimalAlloc, maxBytes, startingByte, static_cast<void*>(nullptr));
        expectInt("ret", expectedResult, result);
        const size_t length = (contents && result > 0) ? static_cast<size_t>(result) + (nullTerminate ? 1 : 0) : 0;
        expectBytes("data", dataNull, expectedData, contents, length);
        return true;
    }
};

}   // namespace detail

inline ReplayResult replay(const Trace& trace, void* fsMain, void* fsBase, const ReplayOpts& opts = ReplayOpts()) {
    detail::Replayer replayer(fsMain, fsBase, opts);
    return replayer.run(trace);
}

}   // namespace conform
