// QueuedLoaderVersion004 (filesystem/IQueuedLoader.h), which the stock DLL serves beside the file system and the launcher
// creates with the other app systems: without it the launcher stops at start ("Unable to create system").
#pragma once

namespace g64fs {

class FileSystem;

// The loader object, laid out as the SDK interface (IAppSystem's 5 slots, then 19). It reads through `files`.
void* queuedLoaderInterface(const FileSystem& files);

}   // namespace g64fs
