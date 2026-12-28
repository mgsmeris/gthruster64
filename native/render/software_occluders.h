// Occlusion culling with the current frame's own world (shaderapi_software_occlusion, docs/software-occlusion.md): the CPU half.
// The world triangles a view draws are rasterised on worker threads into a grid of cells, each holding a view distance at which the
// whole cell is certainly covered; a box is hidden when every cell it touches is covered nearer than the box's nearest corner. The
// grid belongs to the view the box is drawn in, so it holds for a moving eye. No SDK and no D3D (C++20): the material system's
// software_occlusion.cpp feeds it.
//
// Why a covered cell has no holes. Take any set of triangles that face the eye. The outline of the area they cover is made of
// edges that have no neighbour of the set on their other side. A cell that the set touches and that no such edge crosses therefore
// lies wholly inside the area, and its farthest covering point is no farther than the farthest point of the set's triangles in it.
// So per set: the farthest distance of every triangle in every cell it touches, then every cell an open edge touches is taken out.
// Any set is sound; the sets used are groups of triangles that meet at outward (or at inward) edges, so that a set seldom has a
// second layer behind its first. A cell keeps the nearest distance of all sets.
//
// Distances are kept as 1 / view distance (linear on the screen): larger is nearer, 0 is not covered. Matrices are in the shader
// API's layout (row vectors, clip = point * view * projection).
#pragma once
#include <immintrin.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace occlusion::software {

// ---- row kernels: SSE2 (every x64 processor) and AVX2, chosen once at run time

struct RowKernels {
    // row[i] = min(row[i], max(start + i * step, lowest))
    void (*lowerToRamp)(float* row, int count, float start, float step, float lowest);
    // out[i] = max(out[i], row[i]) where row[i] was written (is not FLT_MAX)
    void (*keepNearest)(float* out, const float* row, int count);
    // whether every row[i] > limit
    bool (*allAbove)(const float* row, int count, float limit);
};

namespace detail {

inline void lowerToRampSse2(float* row, int count, float start, float step, float lowest) {
    const __m128 low = _mm_set1_ps(lowest), advance = _mm_set1_ps(4.0f * step), first = _mm_set1_ps(start);
    __m128 index = _mm_mul_ps(_mm_setr_ps(0, 1, 2, 3), _mm_set1_ps(step));
    int i = 0;
    for (; i + 4 <= count; i += 4) {
        _mm_storeu_ps(row + i, _mm_min_ps(_mm_loadu_ps(row + i), _mm_max_ps(_mm_add_ps(first, index), low)));
        index = _mm_add_ps(index, advance);
    }
    for (; i < count; ++i) row[i] = (std::min)(row[i], (std::max)(start + static_cast<float>(i) * step, lowest));
}

inline void keepNearestSse2(float* out, const float* row, int count) {
    const __m128 unwritten = _mm_set1_ps(FLT_MAX);
    int i = 0;
    for (; i + 4 <= count; i += 4) {
        const __m128 value = _mm_loadu_ps(row + i);
        _mm_storeu_ps(out + i, _mm_max_ps(_mm_loadu_ps(out + i), _mm_and_ps(value, _mm_cmplt_ps(value, unwritten))));
    }
    for (; i < count; ++i)
        if (row[i] < FLT_MAX) out[i] = (std::max)(out[i], row[i]);
}

inline bool allAboveSse2(const float* row, int count, float limit) {
    const __m128 bound = _mm_set1_ps(limit);
    int i = 0;
    for (; i + 4 <= count; i += 4)
        if (_mm_movemask_ps(_mm_cmpgt_ps(_mm_loadu_ps(row + i), bound)) != 0xF) return false;
    for (; i < count; ++i)
        if (!(row[i] > limit)) return false;
    return true;
}

inline void lowerToRampAvx2(float* row, int count, float start, float step, float lowest) {
    const __m256 low = _mm256_set1_ps(lowest), advance = _mm256_set1_ps(8.0f * step), first = _mm256_set1_ps(start);
    __m256 index = _mm256_mul_ps(_mm256_setr_ps(0, 1, 2, 3, 4, 5, 6, 7), _mm256_set1_ps(step));
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        _mm256_storeu_ps(row + i, _mm256_min_ps(_mm256_loadu_ps(row + i), _mm256_max_ps(_mm256_add_ps(first, index), low)));
        index = _mm256_add_ps(index, advance);
    }
    _mm256_zeroupper();
    for (; i < count; ++i) row[i] = (std::min)(row[i], (std::max)(start + static_cast<float>(i) * step, lowest));
}

inline void keepNearestAvx2(float* out, const float* row, int count) {
    const __m256 unwritten = _mm256_set1_ps(FLT_MAX);
    int i = 0;
    for (; i + 8 <= count; i += 8) {
        const __m256 value = _mm256_loadu_ps(row + i);
        _mm256_storeu_ps(out + i, _mm256_max_ps(_mm256_loadu_ps(out + i), _mm256_and_ps(value, _mm256_cmp_ps(value, unwritten, _CMP_LT_OQ))));
    }
    _mm256_zeroupper();
    keepNearestSse2(out + i, row + i, count - i);
}

inline bool allAboveAvx2(const float* row, int count, float limit) {
    const __m256 bound = _mm256_set1_ps(limit);
    int i = 0;
    int above = 0xFF;
    for (; i + 8 <= count && above == 0xFF; i += 8) above = _mm256_movemask_ps(_mm256_cmp_ps(_mm256_loadu_ps(row + i), bound, _CMP_GT_OQ));
    _mm256_zeroupper();
    return above == 0xFF && allAboveSse2(row + i, count - i, limit);
}

inline bool processorHasAvx2() {
    int info[4];
    __cpuid(info, 0);
    if (info[0] < 7) return false;
    __cpuid(info, 1);
    constexpr int kOsXsave = 1 << 27, kAvx = 1 << 28, kAvx2 = 1 << 5;
    if ((info[2] & (kOsXsave | kAvx)) != (kOsXsave | kAvx) || (_xgetbv(0) & 6) != 6) return false;
    __cpuidex(info, 7, 0);
    return (info[1] & kAvx2) != 0;
}

}   // namespace detail

inline constexpr RowKernels kSse2Kernels{&detail::lowerToRampSse2, &detail::keepNearestSse2, &detail::allAboveSse2};
inline constexpr RowKernels kAvx2Kernels{&detail::lowerToRampAvx2, &detail::keepNearestAvx2, &detail::allAboveAvx2};

inline const RowKernels& bestKernels() {
    static const RowKernels& kernels = detail::processorHasAvx2() ? kAvx2Kernels : kSse2Kernels;
    return kernels;
}

// ---- what a view hands over

// The vertex positions of one static mesh: a copy that never changes, shared by the mesh and the occluders.
struct MeshPositions {
    std::vector<std::array<float, 3>> points;
};

struct OccluderDraw {
    std::shared_ptr<const MeshPositions> mesh;
    uint32_t firstIndex = 0, indexCount = 0;    // in OccluderView::indices; a triangle list, clockwise seen from its front
};

struct OccluderView {
    double viewProjection[16] = {};
    double nearDistance = 0.0, farDistance = 0.0;   // what the GPU clips at; nothing between them is cut away
    float depthStep = 0.0f;                         // a step of the depth buffer, in 1 / distance
    int width = 0, height = 0;                      // pixels
    std::vector<OccluderDraw> draws;
    std::vector<uint16_t> indices;

    // False for a projection whose depth is not a function of the distance alone.
    bool setMatrices(const float view[16], const float projection[16]) {
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) {
                double sum = 0.0;
                for (int k = 0; k < 4; ++k) sum += static_cast<double>(view[r * 4 + k]) * projection[k * 4 + c];
                viewProjection[r * 4 + c] = sum;
            }
        // depth = a + b / distance, 0 at the near plane and 1 at the far one
        if (projection[11] == 0.0f || projection[14] == 0.0f) return false;
        const double a = static_cast<double>(projection[10]) / projection[11], b = projection[14];
        nearDistance = -b / a;
        farDistance = b / (1.0 - a);
        constexpr double kDepthStep = 1.0 / (1 << 23);    // 24-bit depth, a step either way
        depthStep = static_cast<float>(kDepthStep / std::fabs(b));
        return nearDistance > 0.0 && farDistance > nearDistance;
    }
};

// ---- the world's triangles and how they meet

// Every triangle seen so far, with its neighbours. Triangles are learnt once (the world does not change) and looked up afterwards.
class OccluderTopology {
public:
    enum Partition { Outward, Inward, Partitions };
    static constexpr int32_t kNone = -1;

    struct Triangle {
        std::array<uint32_t, 3> points;         // welded: equal positions are one point
        std::array<int32_t, 3> neighbour{kNone, kNone, kNone};   // across the edge from corner e to corner e + 1
        std::array<uint16_t, 3> corner;         // in its mesh
        int32_t next = kNone;                   // the next triangle of the mesh with the same middle corner
        bool thin = false;                      // (nearly) no area: it only joins its neighbours (a point on another face's edge)
    };

    struct UnknownTriangle {
        std::shared_ptr<const MeshPositions> mesh;
        std::array<uint16_t, 3> corner;
    };

    size_t size() const { return triangles_.size(); }
    const Triangle& triangle(int32_t index) const { return triangles_[static_cast<size_t>(index)]; }
    const std::array<double, 3>& point(uint32_t index) const { return points_[index]; }
    int32_t group(Partition partition, int32_t triangle) const { return groups_[partition][static_cast<size_t>(triangle)]; }
    // The group holds nothing but one plane's triangles: both partitions have the same group.
    bool flatGroup(Partition partition, int32_t triangle) const { return flat_[partition][static_cast<size_t>(group(partition, triangle))] != 0; }

    // The first triangle of the mesh by middle corner, null for a mesh not seen yet; follow Triangle::next.
    const std::vector<int32_t>* trianglesOf(const MeshPositions* mesh) const {
        const auto found = meshes_.find(mesh);
        return found == meshes_.end() ? nullptr : &found->second.byMiddleCorner;
    }
    int32_t find(const std::vector<int32_t>& byMiddleCorner, const std::array<uint16_t, 3>& corner) const {
        for (int32_t t = byMiddleCorner[corner[1]]; t != kNone; t = triangle(t).next)
            if (triangle(t).corner == corner) return t;
        return kNone;
    }

    void learn(const std::vector<UnknownTriangle>& unknown) {
        forgetDestroyedMeshes();
        for (const UnknownTriangle& entry : unknown) add(entry);
        for (int p = 0; p < Partitions; ++p) flattenGroups(static_cast<Partition>(p));
    }

private:
    static constexpr double kThinHeight = 0.1;      // units
    static constexpr double kFlat = 0.05;           // units a neighbour may leave the plane and still be in it

    struct Mesh {
        std::shared_ptr<const MeshPositions> positions;
        std::vector<int32_t> byMiddleCorner;
    };
    struct PointHash {
        size_t operator()(const std::array<float, 3>& p) const {
            uint32_t bits[3];
            std::memcpy(bits, p.data(), sizeof bits);
            uint64_t h = bits[0] * 0x9E3779B97F4A7C15ull;
            h = (h ^ (h >> 29) ^ bits[1]) * 0xBF58476D1CE4E5B9ull;
            h = (h ^ (h >> 32) ^ bits[2]) * 0x94D049BB133111EBull;
            return static_cast<size_t>(h ^ (h >> 31));
        }
    };

    static uint64_t edgeKey(uint32_t from, uint32_t to) { return static_cast<uint64_t>(from) << 32 | to; }

    // A map change destroys the world's meshes: once a quarter of the triangles belong to meshes nobody else holds, everything is
    // forgotten, and the views that follow teach it again.
    void forgetDestroyedMeshes() {
        size_t dead = 0;
        for (const auto& [key, mesh] : meshes_)
            if (mesh.positions.use_count() == 1) dead += mesh.byMiddleCorner.size();
        size_t all = 0;
        for (const auto& [key, mesh] : meshes_) all += mesh.byMiddleCorner.size();
        if (dead * 4 <= all) return;
        *this = OccluderTopology();
    }

    uint32_t weld(const std::array<float, 3>& position) {
        const std::array<float, 3> key{position[0] + 0.0f, position[1] + 0.0f, position[2] + 0.0f};   // -0 and 0 are one place
        const auto [entry, isNew] = pointIds_.emplace(key, static_cast<uint32_t>(points_.size()));
        if (isNew) points_.push_back({key[0], key[1], key[2]});
        return entry->second;
    }

    void add(const UnknownTriangle& entry) {
        Mesh& mesh = meshes_[entry.mesh.get()];
        if (!mesh.positions) {
            mesh.positions = entry.mesh;
            mesh.byMiddleCorner.assign(entry.mesh->points.size(), kNone);
        }
        if (find(mesh.byMiddleCorner, entry.corner) != kNone) return;
        Triangle triangle;
        triangle.corner = entry.corner;
        for (int c = 0; c < 3; ++c) triangle.points[c] = weld(entry.mesh->points[entry.corner[c]]);
        std::array<double, 4> plane;
        triangle.thin = !planeOf(triangle, plane);
        triangle.next = mesh.byMiddleCorner[entry.corner[1]];
        const auto index = static_cast<int32_t>(triangles_.size());
        mesh.byMiddleCorner[entry.corner[1]] = index;
        for (int e = 0; e < 3; ++e) {
            const uint32_t from = triangle.points[e], to = triangle.points[(e + 1) % 3];
            if (from == to) continue;
            edges_.emplace(edgeKey(from, to), std::pair(index, e));
            const auto other = edges_.find(edgeKey(to, from));
            if (other == edges_.end() || other->second.first == index) continue;
            triangle.neighbour[e] = other->second.first;
            int32_t& back = triangles_[static_cast<size_t>(other->second.first)].neighbour[other->second.second];
            if (back == kNone) back = index;
        }
        triangles_.push_back(triangle);
        planes_.push_back(plane);
        for (std::vector<int32_t>* parents : {&parents_[Outward], &parents_[Inward], &planeParents_}) parents->push_back(index);
        joinNeighbours(index);
    }

    // The plane, its normal out of the front; false for a triangle with (nearly) no area.
    bool planeOf(const Triangle& triangle, std::array<double, 4>& plane) const {
        plane = {};
        const auto &a = points_[triangle.points[0]], &b = points_[triangle.points[1]], &c = points_[triangle.points[2]];
        const double u[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]}, v[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
        const double w[3] = {c[0] - b[0], c[1] - b[1], c[2] - b[2]};
        const double n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        const double length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        const auto squared = [](const double (&s)[3]) { return s[0] * s[0] + s[1] * s[1] + s[2] * s[2]; };
        const double longest = std::sqrt((std::max)({squared(u), squared(v), squared(w)}));
        if (!(length > kThinHeight * longest)) return false;
        for (int k = 0; k < 3; ++k) plane[k] = n[k] / length;
        plane[3] = plane[0] * a[0] + plane[1] * a[1] + plane[2] * a[2];
        return true;
    }

    // The triangles with an area that `triangle` meets across its edges, thin ones passed through.
    void solidNeighbours(int32_t index, std::vector<int32_t>& found) const {
        constexpr size_t kMostVisited = 24;
        std::vector<int32_t> open{index}, visited{index};
        while (!open.empty() && visited.size() < kMostVisited) {
            const Triangle& from = triangle(open.back());
            open.pop_back();
            for (const int32_t n : from.neighbour) {
                if (n == kNone || std::find(visited.begin(), visited.end(), n) != visited.end()) continue;
                visited.push_back(n);
                if (triangle(n).thin) open.push_back(n);
                else found.push_back(n);
            }
        }
    }

    void joinNeighbours(int32_t index) {
        std::vector<int32_t> met;
        solidNeighbours(index, met);
        if (!triangle(index).thin) {
            for (const int32_t n : met) join(index, n);
            return;
        }
        for (size_t i = 0; i < met.size(); ++i)
            for (size_t k = i + 1; k < met.size(); ++k) join(met[i], met[k]);
    }

    void join(int32_t a, int32_t b) {
        const double height = (std::max)(reach(a, b), reach(b, a));
        const bool flat = std::fabs(height) <= kFlat;
        if (flat) unite(planeParents_, a, b);
        if (flat || height < 0.0) unite(parents_[Outward], a, b);
        if (flat || height > 0.0) unite(parents_[Inward], a, b);
    }
    // How far `other` goes in front of the plane of `of`, or (negative) stays behind it.
    double reach(int32_t of, int32_t other) const {
        const std::array<double, 4>& plane = planes_[static_cast<size_t>(of)];
        double largest = 0.0;
        for (const uint32_t p : triangle(other).points) {
            const double d = plane[0] * points_[p][0] + plane[1] * points_[p][1] + plane[2] * points_[p][2] - plane[3];
            if (std::fabs(d) > std::fabs(largest)) largest = d;
        }
        return largest;
    }

    static int32_t rootOf(std::vector<int32_t>& parents, int32_t index) {
        while (parents[static_cast<size_t>(index)] != index) {
            int32_t& parent = parents[static_cast<size_t>(index)];
            parent = parents[static_cast<size_t>(parent)];
            index = parent;
        }
        return index;
    }
    static void unite(std::vector<int32_t>& parents, int32_t a, int32_t b) {
        const int32_t rootA = rootOf(parents, a), rootB = rootOf(parents, b);
        parents[static_cast<size_t>((std::max)(rootA, rootB))] = (std::min)(rootA, rootB);
    }

    void flattenGroups(Partition partition) {
        std::vector<int32_t>& groups = groups_[partition];
        std::vector<uint8_t>& flat = flat_[partition];
        groups.resize(triangles_.size());
        flat.assign(triangles_.size(), 1);
        for (size_t t = 0; t < triangles_.size(); ++t) groups[t] = rootOf(parents_[partition], static_cast<int32_t>(t));
        // a group of one plane: every member is in the plane group of the group's first
        for (size_t t = 0; t < triangles_.size(); ++t)
            if (rootOf(planeParents_, static_cast<int32_t>(t)) != rootOf(planeParents_, groups[t])) flat[static_cast<size_t>(groups[t])] = 0;
    }

    std::vector<std::array<double, 3>> points_;
    std::unordered_map<std::array<float, 3>, uint32_t, PointHash> pointIds_;
    std::unordered_map<uint64_t, std::pair<int32_t, int>> edges_;     // directed: the first triangle with it and which of its edges
    std::unordered_map<const MeshPositions*, Mesh> meshes_;
    std::vector<Triangle> triangles_;
    std::vector<std::array<double, 4>> planes_;
    std::vector<int32_t> parents_[Partitions], planeParents_;         // union-find; a root is its set's lowest triangle
    std::vector<int32_t> groups_[Partitions];
    std::vector<uint8_t> flat_[Partitions];
};

// ---- the grid

class OccluderGrid {
public:
    // An occluder counts as farther than it is by this share before it is compared: rounding of the depth and of the transforms.
    static constexpr float kRelativeSlack = 1e-3f;
    // A box is widened by one pixel: the temporal methods' jitter and rasterisation's rounding of the edges.
    static constexpr double kEdgePixels = 1.0;
    // A corner nearer to the eye plane than this (units) leaves the test: the projection is unreliable there.
    static constexpr double kMinCornerDistance = 1.0;

    int width() const { return width_; }
    int height() const { return height_; }
    int cellPixels() const { return cellPixels_; }
    // 1 / the distance the cell is covered at, 0 where it is not.
    float at(int x, int y) const { return cells_[static_cast<size_t>(y) * width_ + x]; }

    // Whether the box (model space, `modelToWorld` a Source matrix3x4_t) is hidden in the view the grid was made for.
    bool hides(const float boxMin[3], const float boxMax[3], const float modelToWorld[3][4]) const {
        double left = DBL_MAX, top = DBL_MAX, right = -DBL_MAX, bottom = -DBL_MAX, nearest = DBL_MAX;
        const double* m = viewProjection_;
        for (int corner = 0; corner < 8; ++corner) {
            const double p[3] = {corner & 1 ? boxMax[0] : boxMin[0], corner & 2 ? boxMax[1] : boxMin[1], corner & 4 ? boxMax[2] : boxMin[2]};
            double world[3];
            for (int r = 0; r < 3; ++r) world[r] = modelToWorld[r][0] * p[0] + modelToWorld[r][1] * p[1] + modelToWorld[r][2] * p[2] + modelToWorld[r][3];
            const double w = world[0] * m[3] + world[1] * m[7] + world[2] * m[11] + m[15];
            if (!(w >= kMinCornerDistance)) return false;
            const double x = (0.5 + 0.5 * (world[0] * m[0] + world[1] * m[4] + world[2] * m[8] + m[12]) / w) * screenWidth_;
            const double y = (0.5 - 0.5 * (world[0] * m[1] + world[1] * m[5] + world[2] * m[9] + m[13]) / w) * screenHeight_;
            left = (std::min)(left, x);
            right = (std::max)(right, x);
            top = (std::min)(top, y);
            bottom = (std::max)(bottom, y);
            nearest = (std::min)(nearest, w);
        }
        // What lies off the screen is not seen either way: only the part on it is tested.
        left = (std::max)(left - kEdgePixels, 0.0);
        top = (std::max)(top - kEdgePixels, 0.0);
        right = (std::min)(right + kEdgePixels, static_cast<double>(screenWidth_));
        bottom = (std::min)(bottom + kEdgePixels, static_cast<double>(screenHeight_));
        if (!(left < right && top < bottom)) return false;
        const int x0 = static_cast<int>(left / cellPixels_), y0 = static_cast<int>(top / cellPixels_);
        const int x1 = (std::min)(static_cast<int>(right / cellPixels_), width_ - 1), y1 = (std::min)(static_cast<int>(bottom / cellPixels_), height_ - 1);
        const float limit = static_cast<float>(1.0 / nearest) * (1.0f + kRelativeSlack) + depthStep_;
        for (int y = y0; y <= y1; ++y)
            if (!kernels_->allAbove(&cells_[static_cast<size_t>(y) * width_ + x0], x1 - x0 + 1, limit)) return false;
        return true;
    }

private:
    friend class OccluderRasteriser;

    void reset(const OccluderView& view, const RowKernels& kernels) {
        constexpr int kTargetWidth = 240, kMinCellPixels = 4;
        kernels_ = &kernels;
        std::copy_n(view.viewProjection, 16, viewProjection_);
        depthStep_ = view.depthStep;
        screenWidth_ = view.width;
        screenHeight_ = view.height;
        cellPixels_ = (std::max)((view.width + kTargetWidth - 1) / kTargetWidth, kMinCellPixels);
        width_ = (view.width + cellPixels_ - 1) / cellPixels_;
        height_ = (view.height + cellPixels_ - 1) / cellPixels_;
        cells_.assign(static_cast<size_t>(width_) * height_, 0.0f);
    }

    const RowKernels* kernels_ = &kSse2Kernels;
    double viewProjection_[16] = {};
    float depthStep_ = 0.0f;
    int screenWidth_ = 0, screenHeight_ = 0, cellPixels_ = 1, width_ = 0, height_ = 0;
    std::vector<float> cells_;
};

// Runs tasks 0 .. count - 1, on several threads or one; returns when all are done. `thread` is below maxThreads().
class ParallelRunner {
public:
    virtual ~ParallelRunner() = default;
    virtual int maxThreads() const = 0;
    virtual void run(int count, void (*task)(void* user, int index, int thread), void* user) = 0;
};

class SerialRunner final : public ParallelRunner {
public:
    int maxThreads() const override { return 1; }
    void run(int count, void (*task)(void* user, int index, int thread), void* user) override {
        for (int i = 0; i < count; ++i) task(user, i, 0);
    }
};

class OccluderRasteriser {
public:
    explicit OccluderRasteriser(const RowKernels& kernels = bestKernels()) : kernels_(kernels) {}

    // Makes the view's grid from the triangles known so far. Those seen for the first time are left out until learn().
    void rasterise(const OccluderView& view, ParallelRunner& runner, OccluderGrid& grid) {
        view_ = &view;
        grid.reset(view, kernels_);
        grid_ = &grid;
        ++pass_;
        drawn_.resize(topology_.size(), 0);
        facing_.resize(topology_.size(), 0);
        threads_.resize(static_cast<size_t>(runner.maxThreads()));
        for (Thread& thread : threads_) {
            thread.projected.clear();
            thread.unknown.clear();
            thread.cells.assign(grid.cells_.size(), 0.0f);
            thread.scratch.resize(grid.cells_.size());
            thread.ranges.low.resize(static_cast<size_t>(grid.height_));
            thread.ranges.high.resize(static_cast<size_t>(grid.height_));
        }

        slices_.clear();
        for (const OccluderDraw& draw : view.draws)
            for (uint32_t first = 0; first + 3 <= draw.indexCount; first += kSliceIndices)
                slices_.push_back({&draw, first, (std::min)(kSliceIndices, draw.indexCount - first)});
        runThreads(runner, static_cast<int>(slices_.size()), &OccluderRasteriser::projectSlice);

        gatherGroups();
        runThreads(runner, static_cast<int>(groups_.size()), &OccluderRasteriser::rasteriseGroup);
        for (const Thread& thread : threads_) kernels_.keepNearest(grid.cells_.data(), thread.cells.data(), static_cast<int>(grid.cells_.size()));
        view_ = nullptr;
        grid_ = nullptr;
    }

    // Whether the last view showed triangles for the first time.
    bool hasUnknown() const {
        return std::any_of(threads_.begin(), threads_.end(), [](const Thread& thread) { return !thread.unknown.empty(); });
    }

    // Takes in up to `most` of the triangles the last view showed for the first time; the next view uses them. False when some were
    // left out: the next view that draws them finds them unknown again.
    bool learn(size_t most = SIZE_MAX) {
        std::vector<OccluderTopology::UnknownTriangle> unknown;
        for (Thread& thread : threads_) {
            unknown.insert(unknown.end(), thread.unknown.begin(), thread.unknown.end());
            thread.unknown.clear();
        }
        if (unknown.empty()) return true;
        const bool all = unknown.size() <= most;
        if (!all) unknown.resize(most);
        topology_.learn(unknown);   // when it forgets everything first, the old marks are of earlier passes and mean nothing
        return all;
    }

    size_t knownTriangles() const { return topology_.size(); }
    size_t projectedTriangles() const { return projected_.size(); }

private:
    static constexpr uint32_t kSliceIndices = 3 * 256;
    static constexpr double kEdgePad = 1.0 / 32.0;      // cells an open edge is widened by: far more than rounding moves it

    // A triangle on the screen, cut at the near plane: a convex polygon of up to four corners, in cells.
    struct Projected {
        int32_t triangle;
        int8_t corners;
        int8_t edge[4];             // which edge of the triangle leaves the corner; kNearCut for the near plane's
        double x[4], y[4];
        double dx, dy, origin;      // 1 / distance = origin + x * dx + y * dy
        float lowest;               // the smallest 1 / distance at a corner
        float top, bottom, left, right;
    };
    static constexpr int8_t kNearCut = 3;

    struct Slice {
        const OccluderDraw* draw;
        uint32_t first, count;
    };
    struct Group {
        OccluderTopology::Partition partition;
        uint32_t first, count;      // in members_
    };
    // The x range a shape has in each row of cells, from its edges.
    struct RowRanges {
        std::vector<double> low, high;
        int first = 0, last = -1;

        void clear(int firstRow, int lastRow) {
            first = firstRow;
            last = lastRow;
            std::fill(low.begin() + first, low.begin() + last + 1, DBL_MAX);
            std::fill(high.begin() + first, high.begin() + last + 1, -DBL_MAX);
        }
        // Adds the segment to the rows it passes, each row taller by `pad` above and below.
        void add(double x0, double y0, double x1, double y1, double pad) {
            if (y0 > y1) {
                std::swap(x0, x1);
                std::swap(y0, y1);
            }
            if (y1 + pad < first || y0 - pad > last + 1.0) return;
            const int from = (std::max)(first, static_cast<int>((std::max)(y0 - pad, 0.0)));
            const int to = y1 + pad < last ? static_cast<int>(y1 + pad) : last;
            const double slope = y1 > y0 ? (x1 - x0) / (y1 - y0) : 0.0;
            const double left = (std::min)(x0, x1), right = (std::max)(x0, x1);
            const double atRow = x0 - y0 * slope;       // the line's x at row 0
            const double rise = slope * (0.5 + pad);
            const double reach = std::fabs(rise);
            for (int y = from; y <= to; ++y) {
                const double middle = atRow + (y + 0.5) * slope;
                low[static_cast<size_t>(y)] = (std::min)(low[static_cast<size_t>(y)], (std::max)(middle - reach, left));
                high[static_cast<size_t>(y)] = (std::max)(high[static_cast<size_t>(y)], (std::min)(middle + reach, right));
            }
        }
    };
    struct Thread {
        std::vector<Projected> projected;
        std::vector<OccluderTopology::UnknownTriangle> unknown;
        std::vector<float> cells;       // the nearest of the groups this thread did
        std::vector<float> scratch;     // the group being done
        RowRanges ranges;
    };
    struct CellRect {
        int left, top, right, bottom;   // inclusive
    };

    void runThreads(ParallelRunner& runner, int count, void (OccluderRasteriser::*step)(int index, Thread& thread)) {
        struct Call {
            OccluderRasteriser* self;
            void (OccluderRasteriser::*step)(int, Thread&);
        } call{this, step};
        runner.run(count, [](void* user, int index, int thread) {
            const Call& c = *static_cast<Call*>(user);
            (c.self->*c.step)(index, c.self->threads_[static_cast<size_t>(thread)]);
        }, &call);
    }

    // Marks are written by several threads when a triangle is drawn twice in a view; both write the same value.
    static void mark(uint32_t& at, uint32_t value) { std::atomic_ref(at).store(value, std::memory_order_relaxed); }

    void projectSlice(int index, Thread& thread) {
        const Slice& slice = slices_[static_cast<size_t>(index)];
        const std::vector<int32_t>* known = topology_.trianglesOf(slice.draw->mesh.get());
        const size_t vertexCount = slice.draw->mesh->points.size();
        const uint16_t* indices = view_->indices.data() + slice.draw->firstIndex + slice.first;
        for (uint32_t i = 0; i + 3 <= slice.count; i += 3) {
            const std::array<uint16_t, 3> corner{indices[i], indices[i + 1], indices[i + 2]};
            if (corner[0] >= vertexCount || corner[1] >= vertexCount || corner[2] >= vertexCount) continue;
            const int32_t triangle = known ? topology_.find(*known, corner) : OccluderTopology::kNone;
            if (triangle == OccluderTopology::kNone) {
                thread.unknown.push_back({slice.draw->mesh, corner});
                continue;
            }
            mark(drawn_[static_cast<size_t>(triangle)], pass_);
            if (!topology_.triangle(triangle).thin) project(triangle, thread);
        }
    }

    void project(int32_t index, Thread& thread) {
        const OccluderTopology::Triangle& triangle = topology_.triangle(index);
        const double* m = view_->viewProjection;
        const double scaleX = 0.5 * view_->width / grid_->cellPixels_, scaleY = 0.5 * view_->height / grid_->cellPixels_;
        double h[3][3];     // cells times distance, and the distance
        for (int c = 0; c < 3; ++c) {
            const std::array<double, 3>& p = topology_.point(triangle.points[c]);
            const double w = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
            h[c][0] = (w + p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12]) * scaleX;
            h[c][1] = (w - (p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13])) * scaleY;
            h[c][2] = w;
        }
        const double nearCut = view_->nearDistance * 1.001;
        if (h[0][2] < nearCut && h[1][2] < nearCut && h[2][2] < nearCut) return;
        if ((std::max)({h[0][2], h[1][2], h[2][2]}) >= view_->farDistance * 0.999) return;

        // The facing and the plane of 1 / distance, from the corners before any cut: the solution (dx, dy, origin) of
        // dot(corner, plane) = 1 at every corner. The determinant is positive for a triangle clockwise on the screen (y down).
        const auto cross = [](const double (&a)[3], const double (&b)[3], double (&out)[3]) {
            out[0] = a[1] * b[2] - a[2] * b[1];
            out[1] = a[2] * b[0] - a[0] * b[2];
            out[2] = a[0] * b[1] - a[1] * b[0];
        };
        double c12[3], c20[3], c01[3];
        cross(h[1], h[2], c12);
        cross(h[2], h[0], c20);
        cross(h[0], h[1], c01);
        const double determinant = h[0][0] * c12[0] + h[0][1] * c12[1] + h[0][2] * c12[2];
        const auto size = [](const double (&a)[3]) { return std::fabs(a[0]) + std::fabs(a[1]) + std::fabs(a[2]); };
        constexpr double kEdgeOn = 1e-10;       // seen from its side: no area, and its plane would be noise
        if (!(determinant > kEdgeOn * size(h[0]) * size(h[1]) * size(h[2]))) return;

        Projected p;
        p.triangle = index;
        p.corners = 0;
        p.dx = (c12[0] + c20[0] + c01[0]) / determinant;
        p.dy = (c12[1] + c20[1] + c01[1]) / determinant;
        p.origin = (c12[2] + c20[2] + c01[2]) / determinant;
        double lowest = DBL_MAX, left = DBL_MAX, right = -DBL_MAX, top = DBL_MAX, bottom = -DBL_MAX;
        const auto emit = [&](double x, double y, double w, int8_t edge) {
            p.x[p.corners] = x / w;
            p.y[p.corners] = y / w;
            p.edge[p.corners] = edge;
            lowest = (std::min)(lowest, 1.0 / w);
            left = (std::min)(left, p.x[p.corners]);
            right = (std::max)(right, p.x[p.corners]);
            top = (std::min)(top, p.y[p.corners]);
            bottom = (std::max)(bottom, p.y[p.corners]);
            ++p.corners;
        };
        for (int c = 0; c < 3; ++c) {
            const double (&from)[3] = h[c], (&to)[3] = h[(c + 1) % 3];
            const bool fromKept = from[2] >= nearCut, toKept = to[2] >= nearCut;
            if (fromKept) emit(from[0], from[1], from[2], static_cast<int8_t>(c));
            if (fromKept == toKept) continue;
            const double t = (nearCut - from[2]) / (to[2] - from[2]);
            // leaving the kept side, the next edge runs along the cut; coming back, the rest of this edge follows
            emit(from[0] + (to[0] - from[0]) * t, from[1] + (to[1] - from[1]) * t, nearCut, fromKept ? kNearCut : static_cast<int8_t>(c));
        }
        mark(facing_[static_cast<size_t>(index)], pass_);
        if (right < 0.0 || bottom < 0.0 || left > grid_->width_ || top > grid_->height_) return;
        p.lowest = static_cast<float>(lowest);
        p.left = static_cast<float>((std::max)(left, 0.0));
        p.top = static_cast<float>((std::max)(top, 0.0));
        p.right = static_cast<float>((std::min)(right, static_cast<double>(grid_->width_)));
        p.bottom = static_cast<float>((std::min)(bottom, static_cast<double>(grid_->height_)));
        thread.projected.push_back(p);
    }

    // Lists the projected triangles by group, once for each partition.
    void gatherGroups() {
        projected_.clear();
        for (const Thread& thread : threads_)
            for (const Projected& p : thread.projected) projected_.push_back(&p);
        groups_.clear();
        members_.clear();
        groupAt_.assign(topology_.size(), OccluderTopology::kNone);
        for (const OccluderTopology::Partition partition : {OccluderTopology::Outward, OccluderTopology::Inward}) {
            const size_t firstGroup = groups_.size();
            const auto included = [&](const Projected& p) { return partition == OccluderTopology::Outward || !topology_.flatGroup(partition, p.triangle); };
            for (const Projected* p : projected_) {
                if (!included(*p)) continue;
                int32_t& at = groupAt_[static_cast<size_t>(topology_.group(partition, p->triangle))];
                if (at == OccluderTopology::kNone) {
                    at = static_cast<int32_t>(groups_.size());
                    groups_.push_back({partition, 0, 0});
                }
                ++groups_[static_cast<size_t>(at)].count;
            }
            auto next = static_cast<uint32_t>(members_.size());
            for (size_t g = firstGroup; g < groups_.size(); ++g) {
                groups_[g].first = next;
                next += std::exchange(groups_[g].count, 0);
            }
            members_.resize(next);
            for (const Projected* p : projected_) {
                if (!included(*p)) continue;
                Group& group = groups_[static_cast<size_t>(groupAt_[static_cast<size_t>(topology_.group(partition, p->triangle))])];
                members_[group.first + group.count++] = p;
            }
            for (size_t g = firstGroup; g < groups_.size(); ++g)
                groupAt_[static_cast<size_t>(topology_.group(partition, members_[groups_[g].first]->triangle))] = OccluderTopology::kNone;
        }
    }

    void rasteriseGroup(int index, Thread& thread) {
        const Group& group = groups_[static_cast<size_t>(index)];
        const std::span<const Projected* const> members(members_.data() + group.first, group.count);
        float left = FLT_MAX, top = FLT_MAX, right = 0.0f, bottom = 0.0f;
        for (const Projected* p : members) {
            left = (std::min)(left, p->left);
            top = (std::min)(top, p->top);
            right = (std::max)(right, p->right);
            bottom = (std::max)(bottom, p->bottom);
        }
        const CellRect rect{static_cast<int>(left), static_cast<int>(top), (std::min)(static_cast<int>(right), grid_->width_ - 1),
                            (std::min)(static_cast<int>(bottom), grid_->height_ - 1)};
        const int columns = rect.right - rect.left + 1;
        if (columns <= 0 || rect.bottom < rect.top) return;
        for (int y = rect.top; y <= rect.bottom; ++y) std::fill_n(row(thread.scratch, y) + rect.left, columns, FLT_MAX);
        for (const Projected* p : members) coverTriangle(*p, thread);
        for (const Projected* p : members) {
            for (int c = 0; c < p->corners; ++c) {
                if (p->edge[c] != kNearCut && closed(p->triangle, p->edge[c], group.partition, topology_.group(group.partition, p->triangle), 0)) continue;
                openEdge(p->x[c], p->y[c], p->x[(c + 1) % p->corners], p->y[(c + 1) % p->corners], rect, thread);
            }
        }
        for (int y = rect.top; y <= rect.bottom; ++y) kernels_.keepNearest(row(thread.cells, y) + rect.left, row(thread.scratch, y) + rect.left, columns);
    }

    // Whether the group goes on beyond the edge: its neighbour there is drawn, faces the eye and is of the group. A thin neighbour
    // has no area of its own, so what lies beyond its other edges must be there.
    bool closed(int32_t index, int edge, OccluderTopology::Partition partition, int32_t group, int depth) const {
        constexpr int kMostThin = 12;
        const int32_t other = topology_.triangle(index).neighbour[static_cast<size_t>(edge)];
        if (other == OccluderTopology::kNone || drawn_[static_cast<size_t>(other)] != pass_) return false;
        const OccluderTopology::Triangle& beyond = topology_.triangle(other);
        if (!beyond.thin) return facing_[static_cast<size_t>(other)] == pass_ && topology_.group(partition, other) == group;
        if (depth == kMostThin) return false;
        const uint32_t from = topology_.triangle(index).points[static_cast<size_t>(edge)];
        for (int e = 0; e < 3; ++e) {
            const uint32_t a = beyond.points[static_cast<size_t>(e)], b = beyond.points[static_cast<size_t>((e + 1) % 3)];
            const bool shared = b == from && a == topology_.triangle(index).points[static_cast<size_t>((edge + 1) % 3)];
            if (a != b && !shared && !closed(other, e, partition, group, depth + 1)) return false;
        }
        return true;
    }

    float* row(std::vector<float>& cells, int y) const { return cells.data() + static_cast<size_t>(y) * grid_->width_; }

    // Lowers 1 / distance in every cell the triangle touches to the lowest it has there.
    void coverTriangle(const Projected& p, Thread& thread) const {
        const int firstRow = static_cast<int>(p.top), lastRow = (std::min)(static_cast<int>(p.bottom), grid_->height_ - 1);
        if (firstRow > lastRow) return;
        RowRanges& ranges = thread.ranges;
        ranges.clear(firstRow, lastRow);
        for (int c = 0; c < p.corners; ++c) ranges.add(p.x[c], p.y[c], p.x[(c + 1) % p.corners], p.y[(c + 1) % p.corners], 0.0);
        const double right = grid_->width_ - 1.0;
        const double column = p.dx < 0.0 ? 1.0 : 0.0, line = p.dy < 0.0 ? 1.0 : 0.0;    // the corner of a cell where the plane is lowest
        for (int y = firstRow; y <= lastRow; ++y) {
            const double low = ranges.low[static_cast<size_t>(y)], high = ranges.high[static_cast<size_t>(y)];
            if (high < 0.0 || low > right || low > high) continue;
            const int first = static_cast<int>((std::max)(low, 0.0)), last = static_cast<int>((std::min)(high, right));
            const double start = p.origin + p.dx * (first + column) + p.dy * (y + line);
            kernels_.lowerToRamp(row(thread.scratch, y) + first, last - first + 1, static_cast<float>(start), static_cast<float>(p.dx), p.lowest);
        }
    }

    // Takes every cell the edge touches out of the group.
    void openEdge(double x0, double y0, double x1, double y1, const CellRect& rect, Thread& thread) const {
        const double top = (std::min)(y0, y1) - kEdgePad, bottom = (std::max)(y0, y1) + kEdgePad;
        if (bottom < rect.top || top >= rect.bottom + 1.0) return;
        const int firstRow = static_cast<int>((std::max)(top, static_cast<double>(rect.top)));
        const int lastRow = static_cast<int>((std::min)(bottom, static_cast<double>(rect.bottom)));
        RowRanges& ranges = thread.ranges;
        ranges.clear(firstRow, lastRow);
        ranges.add(x0, y0, x1, y1, kEdgePad);
        for (int y = firstRow; y <= lastRow; ++y) {
            const double low = ranges.low[static_cast<size_t>(y)] - kEdgePad, high = ranges.high[static_cast<size_t>(y)] + kEdgePad;
            if (low > high || high < rect.left || low >= rect.right + 1.0) continue;
            const int first = static_cast<int>((std::max)(low, static_cast<double>(rect.left)));
            const int last = static_cast<int>((std::min)(high, static_cast<double>(rect.right)));
            std::fill_n(row(thread.scratch, y) + first, last - first + 1, 0.0f);
        }
    }

    const RowKernels& kernels_;
    OccluderTopology topology_;
    const OccluderView* view_ = nullptr;
    OccluderGrid* grid_ = nullptr;
    uint32_t pass_ = 0;
    std::vector<uint32_t> drawn_, facing_;      // by triangle: the last pass it was drawn in, and faced the eye in
    std::vector<Thread> threads_;
    std::vector<Slice> slices_;
    std::vector<const Projected*> projected_, members_;
    std::vector<Group> groups_;
    std::vector<int32_t> groupAt_;
};

// ---- which views get a grid

// A grid takes the workers' time and may make the game thread wait, and in open country or in a closed room it hides next to nothing.
// So the views' grids are judged by what they saved: while they do not pay, there is a rest without any, then a trial of a few views.
class GridSchedule {
public:
    using Time = std::chrono::steady_clock::time_point;
    static constexpr double kPropMicroseconds = 4.0;    // what a prop that is not drawn saves the game thread and the render thread
    static constexpr double kGridMicroseconds = 32.0;   // what a grid must save beyond the wait for it, for the workers' time
    static constexpr int kTrialViews = 4, kJudgedViews = 32;
    static constexpr int kViewsWithoutWait = 16;        // from the one whose wait ran out; each further wait in vain doubles them
    static constexpr int kMostViewsWithoutWait = 1024;
    static constexpr int kViewsInTime = 8;              // in a row, whose grid a wait would have got: waits are allowed again
    static constexpr std::chrono::milliseconds kShortestRest{250}, kLongestRest{1000};

    // A view begins: whether it gets a grid.
    bool beginView(Time now) {
        if (viewsWithoutWait_ > 0) --viewsWithoutWait_;
        if (state_ != State::Resting) return true;
        if (now < restEnds_) return false;
        startTrial();
        return true;
    }
    // Such a view is over. `complete`: its grid had all the world it could have; an incomplete one is no proof that grids do not pay.
    void endView(uint32_t hiddenProps, double waitedMicroseconds, bool complete, Time now) {
        const double saved = hiddenProps * kPropMicroseconds - waitedMicroseconds - kGridMicroseconds;
        if (state_ == State::Trial) {
            if (saved > 0.0) {
                state_ = State::Working;
                rest_ = kShortestRest;
                startJudging();
            } else if (complete && --viewsLeft_ == 0) {
                startRest(now);
            }
            return;
        }
        saved_ += saved;
        if (--viewsLeft_ > 0) return;
        if (saved_ > 0.0) startJudging();
        else startRest(now);
    }
    bool pays() const { return state_ == State::Working; }

    // Whether the game thread may wait for a grid that is not ready. A machine too busy for it in one view is so in the next ones too.
    bool mayWait() const { return viewsWithoutWait_ == 0; }
    void waitEnded(bool gridReady) {
        viewsInTime_ = 0;
        if (gridReady) {
            nextWithoutWait_ = kViewsWithoutWait;
            return;
        }
        viewsWithoutWait_ = nextWithoutWait_;
        nextWithoutWait_ = (std::min)(nextWithoutWait_ * 2, kMostViewsWithoutWait);
    }
    // A view that found its grid missing and did not wait for it is over. `inTime`: the grid came within the time a wait may take.
    void viewWithoutWait(bool inTime) {
        viewsInTime_ = inTime ? viewsInTime_ + 1 : 0;
        if (viewsInTime_ < kViewsInTime) return;
        viewsInTime_ = 0;
        viewsWithoutWait_ = 0;
        nextWithoutWait_ = kViewsWithoutWait;
    }

private:
    enum class State { Trial, Working, Resting };

    void startTrial() {
        state_ = State::Trial;
        viewsLeft_ = kTrialViews;
    }
    void startJudging() {
        viewsLeft_ = kJudgedViews;
        saved_ = 0.0;
    }
    void startRest(Time now) {
        state_ = State::Resting;
        restEnds_ = now + rest_;
        rest_ = (std::min)(rest_ * 2, kLongestRest);
    }

    State state_ = State::Trial;
    int viewsLeft_ = kTrialViews;       // of the trial, or until the working grids are judged again
    int viewsWithoutWait_ = 0;          // still to come
    int nextWithoutWait_ = kViewsWithoutWait;   // after the next wait in vain
    int viewsInTime_ = 0;
    double saved_ = 0.0;                // microseconds, since the last judgement
    std::chrono::milliseconds rest_ = kShortestRest;    // the next one
    Time restEnds_{};
};

}   // namespace occlusion::software
