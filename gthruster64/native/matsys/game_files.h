// The game's files as the engine's file system serves them (VBaseFileSystem011): loose files, VPK packs, addons and the pack
// file inside a map all take part, so a material or texture the map carries is found like any other.
//
// One object serves both readers of files in the material system: the .vmt loader (VmtFileSource) and the texture library
// (FileOpener, which reads a VTF's byte ranges through a handle that stays open while the texture streams in).
#pragma once
#include <memory>
#include <string_view>
#include <vector>

#include "render/textures/byte_source.h"
#include "vmt.h"

namespace g64ms {

// The slots of VBaseFileSystem011 this DLL calls (fs/abi.h baseslot numbers; the overloads of Size are in MSVC's
// reverse order, so the name form is slot 6 and the handle form slot 7). FileHandle_t is a pointer in GMod x64.
class BaseFileSystemSlots {
public:
    virtual int Read(void* output, int size, void* file) = 0;                                    // 0
    virtual int Write(const void* input, int size, void* file) = 0;                              // 1
    virtual void* Open(const char* fileName, const char* options, const char* pathId) = 0;       // 2
    virtual void Close(void* file) = 0;                                                          // 3
    virtual void Seek(void* file, int position, int seekType) = 0;                               // 4
    virtual unsigned int Tell(void* file) = 0;                                                   // 5
    virtual unsigned int SizeByName(const char* fileName, const char* pathId) = 0;               // 6
    virtual unsigned int SizeByHandle(void* file) = 0;                                           // 7
};

class GameFiles final : public VmtFileSource, public g64tex::FileOpener {
public:
    // `fileSystem` must outlive this object. Files are looked up under the search path ID "GAME".
    explicit GameFiles(BaseFileSystemSlots& fileSystem) : fileSystem_(fileSystem) {}

    // VmtFileSource: the whole file.
    bool read(std::string_view path, std::vector<char>& bytes) override;
    // The file system's size query: no handle is opened. An empty file counts as absent (a material file is never empty).
    bool exists(std::string_view path) override;
    // FileOpener: a file whose ranges can be read from several threads.
    std::unique_ptr<g64tex::ByteSource> open(std::string_view name) const override;

private:
    BaseFileSystemSlots& fileSystem_;
};

}   // namespace g64ms
