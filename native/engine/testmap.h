// The tree of one of the game's own maps for a test program, laid out in memory as Map_LoadModel leaves it, with the map's own visibility.
#pragma once
#include <algorithm>
#include <climits>
#include <cstdio>
#include <string>
#include <vector>

#include "treewalks.h"

namespace testmap
{
namespace tw = treewalks;
using treewalks::At;

inline const char* const MapFolder = "C:\\Program Files (x86)\\Steam\\steamapps\\common\\GarrysMod\\garrysmod\\maps\\";

namespace bsp
{
enum Lump { Planes = 1, Visibility = 4, Nodes = 5, Faces = 7, Leaves = 10, LeafFaces = 16, HdrFaces = 58 };
struct PlaneRecord { float normal[3], distance; int type; };
struct NodeRecord { int plane, children[2]; int16_t minimum[3], maximum[3]; uint16_t firstFace, faceCount; int16_t area, padding; };
struct LeafRecord { int contents; int16_t cluster, areaAndFlags, minimum[3], maximum[3]; uint16_t firstFace, faceCount, firstBrush, brushCount; int16_t water, padding; };
struct FaceRecord { uint16_t plane; uint8_t side, onNode; char rest[52]; };
static_assert(sizeof(PlaneRecord) == 20 && sizeof(NodeRecord) == 32 && sizeof(LeafRecord) == 32 && sizeof(FaceRecord) == 56);
}

class World
{
public:
    bool Load(const std::string& path)
    {
        FILE* file = nullptr;
        if (fopen_s(&file, path.c_str(), "rb")) return false;
        std::fseek(file, 0, SEEK_END);
        file_.resize(static_cast<size_t>(std::ftell(file)));
        std::rewind(file);
        const bool read = std::fread(file_.data(), 1, file_.size(), file) == file_.size();
        std::fclose(file);
        if (!read) return false;
        AddSurfaces();
        AddTree();
        Publish();
        return true;
    }

    char* Data() { return world_; }
    char* Root() { return nodes_.data(); }
    int Surfaces() const { return surfaceCount_; }
    int Nodes() const { return nodeCount_; }
    int Leaves() const { return leafCount_; }
    char* Node(int i) { return nodes_.data() + static_cast<size_t>(i) * tw::node::Size; }
    char* Leaf(int i) { return leaves_.data() + static_cast<size_t>(i) * tw::leaf::Size; }
    const bsp::LeafRecord& Record(int i) const { return leafRecords_[i]; }
    std::vector<bsp::PlaneRecord>& Planes() { return planes_; }

    int LeafAt(const float (&point)[3]) const
    {
        int index = 0;
        while (index >= 0)
        {
            const bsp::PlaneRecord& plane = planes_[static_cast<size_t>(nodeRecords_[index].plane)];
            const float along = point[0] * plane.normal[0] + point[1] * plane.normal[1] + point[2] * plane.normal[2];
            index = nodeRecords_[index].children[along < plane.distance];
        }
        return ~index;
    }

    // As R_MarkLeaves: the leaves of the clusters seen from `leaf`, and every node above them.
    void MarkVisible(int leaf, int frame)
    {
        const int* const header = reinterpret_cast<const int*>(visibility_);
        const size_t rowSize = static_cast<size_t>(header[0] + 7) / 8;
        std::vector<uint8_t> row;
        const int from = leafRecords_[leaf].cluster;
        if (from < 0) row.assign(rowSize, 0xFF);
        else
            for (const uint8_t* packed = reinterpret_cast<const uint8_t*>(visibility_ + header[1 + 2 * from]); row.size() < rowSize; packed++)
            {
                if (*packed) row.push_back(*packed);
                else row.insert(row.end(), *++packed, 0);
            }
        for (int i = 0; i < leafCount_; i++)
        {
            const int cluster = leafRecords_[i].cluster;
            if (cluster < 0 || !(row[static_cast<size_t>(cluster) / 8] >> cluster % 8 & 1)) continue;
            for (char* node = Leaf(i); node && At<int>(node, tw::node::VisFrame) != frame; node = At<char*>(node, tw::node::Parent))
                At<int>(node, tw::node::VisFrame) = frame;
        }
    }

private:
    template <class T> const T* Lump(int which, int& count) const
    {
        constexpr size_t Directory = 8, Entry = 16;
        const char* const entry = file_.data() + Directory + static_cast<size_t>(which) * Entry;
        count = At<int>(entry, 4) / static_cast<int>(sizeof(T));
        return reinterpret_cast<const T*>(file_.data() + At<int>(entry, 0));
    }

    char* Surface(int i) { return surfaces_.data() + static_cast<size_t>(i) * tw::surface::Size; }

    void AddSurfaces()
    {
        int count;
        const auto planes = Lump<bsp::PlaneRecord>(bsp::Planes, count);
        planes_.assign(planes, planes + count);
        auto faces = Lump<bsp::FaceRecord>(bsp::HdrFaces, surfaceCount_);
        if (!surfaceCount_) faces = Lump<bsp::FaceRecord>(bsp::Faces, surfaceCount_);
        surfaces_.resize(static_cast<size_t>(surfaceCount_) * tw::surface::Size);
        for (int i = 0; i < surfaceCount_; i++)
        {
            const uint32_t kindOfSurface = (i % 29 ? 0 : tw::SeenFromBothSides | tw::LeafSeenFromBothSides) | (i % 31 ? 0 : 0x4) | (i % 37 ? 0 : 0x20) |
                                      static_cast<uint32_t>(i % 4) << tw::GroupShift;
            At<uint32_t>(Surface(i), tw::surface::Flags) = (faces[i].onNode ? tw::surface::OnNode : 0) | (faces[i].side ? tw::FacesBack : 0) | kindOfSurface;
            At<const void*>(Surface(i), tw::surface::Plane) = &planes_[faces[i].plane];
            At<int16_t>(Surface(i), tw::depthsurface::SortId) = static_cast<int16_t>(i % 40);
        }
        const auto listed = Lump<uint16_t>(bsp::LeafFaces, count);
        for (int i = 0; i < count; i++) marks_.push_back(Surface(listed[i]));
    }

    template <class Record> static void SetBox(char* node, const Record& record)
    {
        for (size_t axis = 0; axis < 3; axis++)
        {
            At<float>(node, tw::node::Centre + 4 * axis) = 0.5f * static_cast<float>(record.minimum[axis] + record.maximum[axis]);
            At<float>(node, tw::node::Extents + 4 * axis) = 0.5f * static_cast<float>(record.maximum[axis] - record.minimum[axis]);
        }
    }

    void AddTree()
    {
        int visibilitySize;
        visibility_ = Lump<char>(bsp::Visibility, visibilitySize);
        nodeRecords_ = Lump<bsp::NodeRecord>(bsp::Nodes, nodeCount_);
        leafRecords_ = Lump<bsp::LeafRecord>(bsp::Leaves, leafCount_);
        nodes_.resize(static_cast<size_t>(nodeCount_) * tw::node::Size);
        leaves_.resize(static_cast<size_t>(leafCount_) * tw::leaf::Size);
        for (int i = 0; i < leafCount_; i++)
        {
            constexpr int AreaBits = 0x1FF;
            const bsp::LeafRecord& record = leafRecords_[i];
            char* const leaf = Leaf(i);
            At<int>(leaf, tw::node::Contents) = record.contents & INT_MAX;
            At<int16_t>(leaf, tw::node::Area) = static_cast<int16_t>(record.areaAndFlags & AreaBits);
            SetBox(leaf, record);
            At<int16_t>(leaf, tw::leaf::Water) = record.water;
            At<uint16_t>(leaf, tw::leaf::FirstMark) = record.firstFace;
            At<uint16_t>(leaf, tw::leaf::MarkCount) = record.faceCount;
            const auto first = marks_.begin() + record.firstFace;
            const auto onNode = [](const char* s) { return (At<uint32_t>(s, tw::surface::Flags) & tw::surface::OnNode) != 0; };
            At<int16_t>(leaf, tw::leaf::NodeMarkCount) = static_cast<int16_t>(std::stable_partition(first, first + record.faceCount, onNode) - first);
        }
        for (int i = 0; i < nodeCount_; i++)
        {
            const bsp::NodeRecord& record = nodeRecords_[i];
            char* const node = Node(i);
            At<int>(node, tw::node::Contents) = tw::PlainNode;
            At<int16_t>(node, tw::node::Area) = record.area;
            SetBox(node, record);
            At<const void*>(node, tw::node::Plane) = &planes_[static_cast<size_t>(record.plane)];
            At<uint16_t>(node, tw::node::FirstSurface) = record.firstFace;
            At<uint16_t>(node, tw::node::SurfaceCount) = record.faceCount;
            for (size_t side = 0; side < 2; side++)
            {
                const int index = record.children[side];
                char* const child = index >= 0 ? Node(index) : Leaf(~index);
                At<char*>(node, tw::node::Front + side * sizeof(char*)) = child;
                At<char*>(child, tw::node::Parent) = node;
            }
        }
    }

    void Publish()
    {
        At<int>(world_, tw::world::LeafCount) = leafCount_;
        At<char*>(world_, tw::world::Leaves) = leaves_.data();
        At<int>(world_, tw::world::NodeCount) = nodeCount_;
        At<char*>(world_, tw::world::Nodes) = nodes_.data();
        At<int>(world_, tw::world::SurfaceCount) = surfaceCount_;
        At<char*>(world_, tw::world::Surfaces) = surfaces_.data();
        At<char**>(world_, tw::world::MarkSurfaces) = marks_.data();
    }

    std::vector<char> file_, surfaces_, nodes_, leaves_;
    std::vector<bsp::PlaneRecord> planes_;
    std::vector<char*> marks_;
    const char* visibility_ = nullptr;
    const bsp::NodeRecord* nodeRecords_ = nullptr;
    const bsp::LeafRecord* leafRecords_ = nullptr;
    int surfaceCount_ = 0, nodeCount_ = 0, leafCount_ = 0;
    char world_[0x200] = {};
};
}
