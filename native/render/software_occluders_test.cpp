// Offline test of the software occluders (render/software_occluders.h) against rays: random scenes of closed boxes, split walls
// with holes and with points on their neighbours' edges, grounds and rooms, some triangles left out, seen by an eye that moves
// through them. Of every box the grid calls hidden, points are followed back to the eye: each must meet a triangle that faces the
// eye first. Also: both row kernels give the same grid, a whole wall hides what is behind it, triangles learnt in parts end in the
// same grid, a map change is forgotten, and grids that hide little are made rarely. Exits 1 on a failure.
#include "software_occluders.h"

#include <chrono>
#include <cstdio>
#include <random>

namespace {

using namespace occlusion::software;
using Vec = std::array<double, 3>;
using Clock = std::chrono::steady_clock;

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "  ok  " : "  FAIL", what);
    failures += !ok;
}

Vec operator+(const Vec& a, const Vec& b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
Vec operator-(const Vec& a, const Vec& b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
Vec operator*(const Vec& a, double s) { return {a[0] * s, a[1] * s, a[2] * s}; }
double dot(const Vec& a, const Vec& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
Vec cross(const Vec& a, const Vec& b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }

using Random = std::mt19937;
double uniform(Random& random, double low, double high) { return std::uniform_real_distribution<double>(low, high)(random); }
bool chance(Random& random, double p) { return uniform(random, 0.0, 1.0) < p; }

Vec turnedAboutZ(const Vec& v, double angle) { return {v[0] * std::cos(angle) - v[1] * std::sin(angle), v[0] * std::sin(angle) + v[1] * std::cos(angle), v[2]}; }

// A mesh under construction. Triangles are clockwise seen from their front, as Direct3D draws them.
struct Mesh {
    std::shared_ptr<MeshPositions> positions = std::make_shared<MeshPositions>();
    std::vector<uint16_t> indices;

    uint16_t add(const Vec& p) {
        positions->points.push_back({static_cast<float>(p[0]), static_cast<float>(p[1]), static_cast<float>(p[2])});
        return static_cast<uint16_t>(positions->points.size() - 1);
    }
    Vec at(uint16_t i) const { return {positions->points[i][0], positions->points[i][1], positions->points[i][2]}; }
    // A convex face as a fan, given clockwise from its front; as the world's surfaces, it shares no corner with other faces.
    void face(const std::vector<Vec>& corners) {
        const uint16_t first = add(corners[0]);
        for (size_t i = 1; i < corners.size(); ++i) add(corners[i]);
        for (uint16_t i = 1; i + 1 < corners.size(); ++i) indices.insert(indices.end(), {first, static_cast<uint16_t>(first + i), static_cast<uint16_t>(first + i + 1)});
    }
    // origin, and the two sides so that origin, +u, +u+v, +v is clockwise from the front: split into cells, some missing; cells may be split
    // once more, whose middle points then lie on their neighbours' edges, and are given to the neighbours as the map compiler does or not.
    void wall(Random& random, const Vec& origin, const Vec& u, const Vec& v, int columns, int rows, double missing, bool halves, bool repaired) {
        const auto corner = [&](double x, double y) { return origin + u * (x / columns) + v * (y / rows); };
        std::vector<char> split(static_cast<size_t>(columns) * rows);
        for (char& s : split) s = halves && chance(random, 0.4);
        const auto isSplit = [&](int x, int y) { return y >= 0 && y < rows && split[static_cast<size_t>(y) * columns + x]; };
        for (int y = 0; y < rows; ++y)
            for (int x = 0; x < columns; ++x) {
                if (chance(random, missing)) continue;
                if (isSplit(x, y)) {
                    face({corner(x, y), corner(x + 0.5, y), corner(x + 0.5, y + 1), corner(x, y + 1)});
                    face({corner(x + 0.5, y), corner(x + 1, y), corner(x + 1, y + 1), corner(x + 0.5, y + 1)});
                    continue;
                }
                std::vector<Vec> corners{corner(x, y)};
                if (repaired && isSplit(x, y - 1)) corners.push_back(corner(x + 0.5, y));
                corners.push_back(corner(x + 1, y));
                corners.push_back(corner(x + 1, y + 1));
                if (repaired && isSplit(x, y + 1)) corners.push_back(corner(x + 0.5, y + 1));
                corners.push_back(corner(x, y + 1));
                face(corners);
            }
    }
    // A box seen from outside, or from inside (a room).
    void box(Random& random, const Vec& low, const Vec& high, double angle, bool room, int split, double missing) {
        const Vec centre = (low + high) * 0.5;
        const Vec half = (high - low) * 0.5;
        const Vec x = turnedAboutZ({half[0], 0, 0}, angle), y = turnedAboutZ({0, half[1], 0}, angle), z{0, 0, half[2]};
        const bool halves = chance(random, 0.5), repaired = chance(random, 0.7);
        const std::array<std::array<Vec, 3>, 3> axes{{{x, y, z}, {y, z, x}, {z, x, y}}};
        for (const auto& [normal, a, b] : axes)
            for (const double side : {-1.0, 1.0}) {
                // from the front of +normal, a then b (a x b = normal) runs counterclockwise
                const bool flip = (side > 0) == room;
                const Vec &u = flip ? a : b, &v = flip ? b : a;
                wall(random, centre + normal * side - u - v, u * 2.0, v * 2.0, split, split, missing, halves, repaired);
            }
    }
};

struct Triangle {
    Vec a, b, c, normal;    // the normal points out of the front
};

struct Scene {
    std::vector<Mesh> meshes;
    std::vector<Triangle> triangles;

    void finish() {
        for (const Mesh& mesh : meshes)
            for (size_t i = 0; i + 3 <= mesh.indices.size(); i += 3) {
                const Vec a = mesh.at(mesh.indices[i]), b = mesh.at(mesh.indices[i + 1]), c = mesh.at(mesh.indices[i + 2]);
                triangles.push_back({a, b, c, cross(c - a, b - a)});
            }
    }
    // Whether something that faces the eye lies between it and the point.
    bool covered(const Vec& eye, const Vec& point) const {
        const Vec ray = point - eye;
        for (const Triangle& t : triangles) {
            const double facing = dot(t.normal, ray);
            if (facing >= 0.0) continue;    // the back, or along it
            const double along = dot(t.normal, t.a - eye) / facing;
            if (along <= 0.0 || along > 1.0) continue;
            const Vec hit = eye + ray * along;
            // an edge's points belong to both its triangles
            const double tolerance = -1e-7 * dot(t.normal, t.normal);
            if (dot(cross(hit - t.a, t.b - t.a), t.normal) >= tolerance && dot(cross(hit - t.b, t.c - t.b), t.normal) >= tolerance &&
                dot(cross(hit - t.c, t.a - t.c), t.normal) >= tolerance)
                return true;
        }
        return false;
    }
};

struct Camera {
    Vec eye;
    double yaw, pitch, tanX;
    int width, height;
    double nearDistance = 4.0, farDistance = 30000.0;

    // Source's: a right-handed view looking along -z, row vectors.
    void matrices(float view[16], float projection[16]) const {
        const Vec forward{std::cos(yaw) * std::cos(pitch), std::sin(yaw) * std::cos(pitch), std::sin(pitch)};
        const Vec right{std::sin(yaw), -std::cos(yaw), 0.0};
        const Vec up = cross(right, forward), back = forward * -1.0;
        const Vec* axes[3] = {&right, &up, &back};
        std::fill_n(view, 16, 0.0f);
        for (int c = 0; c < 3; ++c) {
            for (int r = 0; r < 3; ++r) view[r * 4 + c] = static_cast<float>((*axes[c])[r]);
            view[12 + c] = static_cast<float>(-dot(eye, *axes[c]));
        }
        view[15] = 1.0f;
        std::fill_n(projection, 16, 0.0f);
        projection[0] = static_cast<float>(1.0 / tanX);
        projection[5] = static_cast<float>(1.0 / tanX * width / height);
        projection[10] = static_cast<float>(farDistance / (nearDistance - farDistance));
        projection[11] = -1.0f;
        projection[14] = static_cast<float>(nearDistance * farDistance / (nearDistance - farDistance));
    }
};

OccluderView viewOf(const Scene& scene, const Camera& camera) {
    OccluderView view;
    float v[16], p[16];
    camera.matrices(v, p);
    if (!view.setMatrices(v, p)) check(false, "the camera's matrices are taken");
    view.width = camera.width;
    view.height = camera.height;
    for (const Mesh& mesh : scene.meshes) {
        view.draws.push_back({mesh.positions, static_cast<uint32_t>(view.indices.size()), static_cast<uint32_t>(mesh.indices.size())});
        view.indices.insert(view.indices.end(), mesh.indices.begin(), mesh.indices.end());
    }
    return view;
}

bool onScreen(const OccluderView& view, const Vec& p) {
    const double* m = view.viewProjection;
    const double w = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
    const double x = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12], y = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
    return w > 0.0 && std::fabs(x) <= w && std::fabs(y) <= w;
}

Scene randomScene(Random& random) {
    Scene scene;
    const double extent = uniform(random, 300.0, 3000.0);
    if (chance(random, 0.7)) {
        Mesh ground;
        const int split = 1 + static_cast<int>(random() % 12);
        ground.wall(random, {-extent * 1.5, -extent * 1.5, 0}, {0, extent * 3, 0}, {extent * 3, 0, 0}, split, split, chance(random, 0.5) ? 0.05 : 0.0, chance(random, 0.5), true);
        scene.meshes.push_back(std::move(ground));
    }
    const int boxes = 1 + static_cast<int>(random() % 14);
    for (int i = 0; i < boxes; ++i) {
        Mesh mesh;
        const Vec size{uniform(random, 0.02, 0.5) * extent, uniform(random, 0.02, 0.5) * extent, uniform(random, 0.05, 0.5) * extent};
        const Vec low{uniform(random, -extent, extent), uniform(random, -extent, extent), chance(random, 0.7) ? 0.0 : uniform(random, -0.2, 0.5) * extent};
        mesh.box(random, low, low + size, chance(random, 0.5) ? 0.0 : uniform(random, 0.0, 6.28), chance(random, 0.25), 1 + static_cast<int>(random() % 5),
                 chance(random, 0.6) ? 0.0 : uniform(random, 0.02, 0.4));
        scene.meshes.push_back(std::move(mesh));
    }
    if (chance(random, 0.4)) {     // a room round everything
        Mesh room;
        room.box(random, {-extent * 1.4, -extent * 1.4, -10}, {extent * 1.4, extent * 1.4, extent}, 0.0, true, 1 + static_cast<int>(random() % 6), 0.0);
        scene.meshes.push_back(std::move(room));
    }
    scene.finish();
    return scene;
}

void randomScenes(int sceneCount) {
    Random random(20261224);
    constexpr int kSteps = 8, kBoxes = 120, kPoints = 48;
    uint64_t tested = 0, hidden = 0, reallyHidden = 0, rays = 0, wrong = 0, gridsDiffer = 0;
    for (int s = 0; s < sceneCount; ++s) {
        const Scene scene = randomScene(random);
        const double extent = 1500.0;
        OccluderRasteriser sse(kSse2Kernels), best;
        SerialRunner runner;
        OccluderGrid grid, sseGrid;
        Camera camera{{uniform(random, -extent, extent), uniform(random, -extent, extent), uniform(random, 5.0, 300.0)}, uniform(random, 0.0, 6.28), 0.0, 1.0, 1920, 1080};
        if (chance(random, 0.3)) camera.width = 1366, camera.height = 768;
        camera.tanX = uniform(random, 0.5, 1.6);
        const Vec step{uniform(random, -30.0, 30.0), uniform(random, -30.0, 30.0), uniform(random, -4.0, 4.0)};
        for (int k = 0; k < kSteps; ++k) {
            camera.eye = camera.eye + step;
            camera.yaw += uniform(random, -0.3, 0.3);
            camera.pitch = uniform(random, -0.5, 0.4);
            const OccluderView view = viewOf(scene, camera);
            best.rasterise(view, runner, grid);
            best.learn();
            sse.rasterise(view, runner, sseGrid);
            sse.learn();
            for (int y = 0; y < grid.height(); ++y)
                for (int x = 0; x < grid.width(); ++x) gridsDiffer += std::fabs(grid.at(x, y) - sseGrid.at(x, y)) > 1e-4f * grid.at(x, y);
            for (int b = 0; b < kBoxes; ++b) {
                const double size = std::exp(uniform(random, std::log(2.0), std::log(200.0)));
                const double distance = uniform(random, 10.0, 3000.0), angle = camera.yaw + uniform(random, -1.0, 1.0);
                const Vec centre = camera.eye + Vec{std::cos(angle) * distance, std::sin(angle) * distance, uniform(random, -0.3, 0.3) * distance};
                const double turn = uniform(random, 0.0, 6.28), scale = uniform(random, 0.5, 2.0);
                const float low[3] = {static_cast<float>(-size * uniform(random, 0.1, 1.0)), static_cast<float>(-size * uniform(random, 0.1, 1.0)), static_cast<float>(-size * uniform(random, 0.1, 1.0))};
                const float high[3] = {static_cast<float>(size * uniform(random, 0.1, 1.0)), static_cast<float>(size * uniform(random, 0.1, 1.0)), static_cast<float>(size * uniform(random, 0.1, 1.0))};
                const float world[3][4] = {{static_cast<float>(scale * std::cos(turn)), static_cast<float>(-scale * std::sin(turn)), 0, static_cast<float>(centre[0])},
                                           {static_cast<float>(scale * std::sin(turn)), static_cast<float>(scale * std::cos(turn)), 0, static_cast<float>(centre[1])},
                                           {0, 0, static_cast<float>(scale), static_cast<float>(centre[2])}};
                const bool answer = grid.hides(low, high, world);
                tested++;
                hidden += answer;
                bool anySeen = false, anyOnScreen = false;
                for (int i = 0; i < kPoints && !(anySeen && !answer); ++i) {
                    // the corners first, then points on the box's sides and in it
                    double p[3];
                    for (int a = 0; a < 3; ++a) p[a] = i < 8 ? (i >> a & 1 ? high[a] : low[a]) : uniform(random, low[a], high[a]);
                    if (i >= 8 && i % 4) p[i % 3] = i & 8 ? high[i % 3] : low[i % 3];
                    Vec at;
                    for (int r = 0; r < 3; ++r) at[r] = world[r][0] * p[0] + world[r][1] * p[1] + world[r][2] * p[2] + world[r][3];
                    if (!onScreen(view, at)) continue;
                    anyOnScreen = true;
                    rays++;
                    if (scene.covered(camera.eye, at)) continue;
                    anySeen = true;
                    if (!answer) continue;
                    if (wrong++ < 5)
                        std::printf("    scene %d step %d box %d: hidden, but its point %.2f %.2f %.2f is seen from %.2f %.2f %.2f\n", s, k, b, at[0], at[1], at[2],
                                    camera.eye[0], camera.eye[1], camera.eye[2]);
                }
                reallyHidden += anyOnScreen && !anySeen;
            }
        }
    }
    std::printf("  %d scenes, %llu boxes, %llu called hidden, %llu with no sampled point seen, %llu rays\n", sceneCount, static_cast<unsigned long long>(tested),
                static_cast<unsigned long long>(hidden), static_cast<unsigned long long>(reallyHidden), static_cast<unsigned long long>(rays));
    check(wrong == 0, "no box called hidden has a point the eye sees");
    check(hidden * 2 > reallyHidden, "more than half of the hidden boxes are found");
    check(gridsDiffer == 0, "both row kernels give the same grid");
}

// One wall of many faces, in front of the eye: what is behind it is hidden from the second view on, what is beside it or in front is not.
void wallCase() {
    Random random(7);
    Scene scene;
    Mesh mesh;
    mesh.wall(random, {500, 300, -200}, {0, 0, 400}, {0, -600, 0}, 7, 9, 0.0, true, true);     // faces -x: towards the eye at the origin
    scene.meshes.push_back(mesh);
    scene.finish();
    check(dot(scene.triangles[0].normal, {-1, 0, 0}) > 0, "the wall faces the eye");
    Camera camera{{0, 0, 0}, 0.0, 0.0, 1.0, 1920, 1080};
    OccluderRasteriser rasteriser;
    SerialRunner runner;
    OccluderGrid grid;
    const auto hides = [&](double x, double y, double z) {
        const float low[3] = {-10, -10, -10}, high[3] = {10, 10, 10};
        const float world[3][4] = {{1, 0, 0, static_cast<float>(x)}, {0, 1, 0, static_cast<float>(y)}, {0, 0, 1, static_cast<float>(z)}};
        return grid.hides(low, high, world);
    };
    rasteriser.rasterise(viewOf(scene, camera), runner, grid);
    check(!hides(700, 0, 0), "nothing is hidden before the wall's triangles are known");
    rasteriser.learn();
    camera.eye = {20, 15, 5};
    rasteriser.rasterise(viewOf(scene, camera), runner, grid);
    check(hides(700, 0, 0) && hides(700, 300, 150) && hides(5000, -1000, 500), "boxes behind the wall are hidden from the moved eye");
    check(!hides(700, 700, 0) && !hides(700, 410, 0) && !hides(300, 0, 0) && !hides(500, 0, 0), "boxes beside, across, in front of and in the wall are not");
    camera.yaw = 3.14159265;
    rasteriser.rasterise(viewOf(scene, camera), runner, grid);
    check(!hides(-700, 0, 0), "nothing is hidden when the eye looks away");
    camera = {{1000, 0, 0}, 3.14159265, 0.0, 1.0, 1920, 1080};
    rasteriser.rasterise(viewOf(scene, camera), runner, grid);
    check(!hides(200, 0, 0), "the wall's back hides nothing");
}

bool sameGrid(const OccluderGrid& a, const OccluderGrid& b) {
    for (int y = 0; y < a.height(); ++y)
        for (int x = 0; x < a.width(); ++x)
            if (a.at(x, y) != b.at(x, y)) return false;
    return true;
}

Scene manyBoxes(unsigned seed) {
    Random random(seed);
    Scene scene;
    for (int i = 0; i < 12; ++i) {
        Mesh mesh;
        const Vec low{uniform(random, -3000, 3000), uniform(random, -3000, 3000), 0};
        mesh.box(random, low, low + Vec{400, 500, 600}, 0.0, false, 5, 0.0);
        scene.meshes.push_back(std::move(mesh));
    }
    scene.finish();
    return scene;
}

// A few triangles learnt after each view end where all learnt at once do, and the views in between hide nothing wrongly: a neighbour
// that is not known leaves its edge open.
void learnsInParts() {
    const Scene scene = manyBoxes(11);
    const Camera camera{{0, 0, 80}, 0.4, 0.0, 1.0, 1920, 1080};
    const OccluderView view = viewOf(scene, camera);
    SerialRunner runner;
    OccluderRasteriser whole, parts;
    OccluderGrid wholeGrid, partsGrid;
    whole.rasterise(view, runner, wholeGrid);
    check(whole.hasUnknown() && whole.learn() && !whole.hasUnknown(), "all triangles are learnt at once without a limit");
    whole.rasterise(view, runner, wholeGrid);
    check(!whole.hasUnknown() && whole.learn(), "a view of known triangles has nothing to learn");

    constexpr size_t kMost = 100;
    size_t known = 0, views = 0;
    bool within = true, conservative = true, all = false;
    for (; !all && views < 1000; ++views) {
        parts.rasterise(view, runner, partsGrid);
        for (int y = 0; y < partsGrid.height(); ++y)
            for (int x = 0; x < partsGrid.width(); ++x) conservative &= partsGrid.at(x, y) <= wholeGrid.at(x, y) * 1.0001f;
        all = parts.learn(kMost);
        within &= parts.knownTriangles() <= known + kMost;
        known = parts.knownTriangles();
    }
    parts.rasterise(view, runner, partsGrid);
    check(all && views > 2 && within && known == whole.knownTriangles(), "a limit spreads the learning over views until all are known");
    check(conservative, "a partly known world covers nothing the whole one does not");
    check(sameGrid(wholeGrid, partsGrid), "learnt in parts or at once, the grid is the same");
}

// The meshes of a map that is gone leave no triangle behind, and the next map's hide as in a new game.
void mapChange() {
    const Camera camera{{0, 0, 80}, 0.4, 0.0, 1.0, 1920, 1080};
    SerialRunner runner;
    OccluderRasteriser rasteriser, fresh;
    OccluderGrid grid, freshGrid;
    {
        const Scene old = manyBoxes(21);
        rasteriser.rasterise(viewOf(old, camera), runner, grid);
        rasteriser.learn();
        rasteriser.rasterise(viewOf(old, camera), runner, grid);
    }
    const Scene next = manyBoxes(22);
    const OccluderView view = viewOf(next, camera);
    for (int pass = 0; pass < 2; ++pass) {
        rasteriser.rasterise(view, runner, grid);
        rasteriser.learn();
        fresh.rasterise(view, runner, freshGrid);
        fresh.learn();
    }
    check(rasteriser.knownTriangles() == fresh.knownTriangles(), "the old map's triangles are forgotten");
    check(sameGrid(grid, freshGrid), "the new map's grid is that of a new game");
}

void schedule() {
    using namespace std::chrono_literals;
    GridSchedule::Time now{};
    // Views of 10 ms: how many of them get a grid.
    const auto run = [&](GridSchedule& grids, int views, uint32_t hidden, double waited, bool complete = true) {
        int made = 0;
        for (int i = 0; i < views; ++i, now += 10ms) {
            if (!grids.beginView(now)) continue;
            ++made;
            grids.endView(hidden, waited, complete, now);
        }
        return made;
    };
    GridSchedule grids;
    check(run(grids, 500, 100, 50.0) == 500 && grids.pays(), "grids that hide much are made in every view");
    check(run(grids, 1000, 0, 0.0) < 150 && !grids.pays(), "grids that hide nothing are made rarely");
    now += GridSchedule::kLongestRest;
    check(run(grids, 100, 100, 50.0) == 100 && grids.pays(), "after a rest one good trial brings them back for every view");
    check(run(grids, 1000, 100, 500.0) < 150 && !grids.pays(), "what is hidden must outweigh the wait");

    GridSchedule loading;
    check(run(loading, 200, 0, 0.0, false) == 200, "a trial goes on while the world is not known yet");
    check(run(loading, GridSchedule::kTrialViews + 1, 0, 0.0) == GridSchedule::kTrialViews, "and ends once it is");

    GridSchedule busy;
    check(busy.beginView(now) && busy.mayWait(), "a view may wait for its grid");
    // Views until the next wait, whose grids come too late.
    const auto viewsWithoutWait = [&] {
        int without = 0;
        for (; !busy.mayWait() && without < 5000; ++without) {
            busy.viewWithoutWait(false);
            busy.beginView(now);
        }
        return without;
    };
    for (int expected = GridSchedule::kViewsWithoutWait; expected <= GridSchedule::kMostViewsWithoutWait; expected *= 2) {
        busy.waitEnded(false);
        check(viewsWithoutWait() == expected, "each wait in vain doubles the views that do not wait");
    }
    busy.waitEnded(false);
    check(viewsWithoutWait() == GridSchedule::kMostViewsWithoutWait, "up to a limit");
    busy.waitEnded(true);
    check(busy.mayWait(), "after a wait that got its grid the next view may wait");
    busy.waitEnded(false);
    check(viewsWithoutWait() == GridSchedule::kViewsWithoutWait, "and the doubling starts again");

    busy.waitEnded(false);
    busy.waitEnded(false);
    for (int i = 0; i < 3 * GridSchedule::kViewsInTime; ++i) busy.viewWithoutWait(i % GridSchedule::kViewsInTime != 0);
    check(!busy.mayWait(), "single grids in time do not bring the waits back");
    busy.viewWithoutWait(false);
    for (int i = 0; i < GridSchedule::kViewsInTime; ++i) {
        check(!busy.mayWait(), "nor do fewer in a row");
        busy.viewWithoutWait(true);
    }
    check(busy.mayWait(), "enough in a row do");
    busy.waitEnded(false);
    check(viewsWithoutWait() == GridSchedule::kViewsWithoutWait, "with the shortest rest after the next wait in vain");
}

// The cost of a city's worth of triangles on one thread.
void cost() {
    Random random(3);
    Scene scene;
    for (int i = 0; i < 24; ++i) {
        Mesh mesh;
        for (int k = 0; k < 12; ++k) {
            const Vec low{uniform(random, -6000, 6000), uniform(random, -6000, 6000), 0};
            mesh.box(random, low, low + Vec{uniform(random, 200, 900), uniform(random, 200, 900), uniform(random, 200, 1500)}, 0.0, false, 4, 0.0);
        }
        scene.meshes.push_back(std::move(mesh));
    }
    scene.finish();
    Camera camera{{0, 0, 64}, 0.0, 0.0, 1.0, 1920, 1080};
    OccluderRasteriser rasteriser;
    SerialRunner runner;
    OccluderGrid grid;
    OccluderView view = viewOf(scene, camera);
    // the engine sends no surface that faces away
    std::vector<uint16_t> facing;
    size_t triangle = 0;
    for (OccluderDraw& draw : view.draws) {
        const auto first = static_cast<uint32_t>(facing.size());
        for (uint32_t i = 0; i < draw.indexCount; i += 3, ++triangle) {
            const Triangle& t = scene.triangles[triangle];
            if (dot(t.normal, camera.eye - t.a) <= 0.0) continue;
            const auto corner = view.indices.begin() + draw.firstIndex + i;
            facing.insert(facing.end(), corner, corner + 3);
        }
        draw.firstIndex = first;
        draw.indexCount = static_cast<uint32_t>(facing.size()) - first;
    }
    view.indices = std::move(facing);
    const auto milliseconds = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    rasteriser.rasterise(view, runner, grid);
    auto start = Clock::now();
    rasteriser.learn();
    const double learning = milliseconds(Clock::now() - start);
    double best = 1e9;
    for (int i = 0; i < 20; ++i) {
        start = Clock::now();
        rasteriser.rasterise(view, runner, grid);
        best = (std::min)(best, milliseconds(Clock::now() - start));
    }
    std::printf("  %zu triangles drawn, %zu face the eye on the screen: %.2f ms on one thread (%s), learnt in %.2f ms\n", view.indices.size() / 3, rasteriser.projectedTriangles(),
                best, &bestKernels() == &kAvx2Kernels ? "AVX2" : "SSE2", learning);
}

}   // namespace

int main(int argc, char** argv) {
    wallCase();
    learnsInParts();
    mapChange();
    schedule();
    randomScenes(argc > 1 ? std::atoi(argv[1]) : 150);
    cost();
    std::printf(failures ? "software occluders: %d FAILED\n" : "software occluders: all passed\n", failures);
    return failures ? 1 : 0;
}
