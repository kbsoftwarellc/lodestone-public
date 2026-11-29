// Native unit test for the in-world item picker and the height tables (no engine).
#include "../mods/CairnMap/src/cairn_data.hpp"
#include "../mods/CairnMap/src/cairn_offscreen.hpp"
#include "../mods/CairnMap/src/cairn_point_z.hpp"
#include "../mods/CairnMap/src/cairn_spawn_tell.hpp"
#include "../mods/CairnMap/src/cairn_world_items.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iterator>

using namespace CairnMap;

static void check(bool ok, const char* what)
{
    if (!ok)
    {
        std::printf("FAIL: %s\n", what);
        std::exit(1);
    }
}

static auto item(int layer, uint64_t key, double dist) -> WorldItems::Item
{
    WorldItems::Item it;
    it.layer = layer;
    it.key = key;
    it.dist = dist;
    return it;
}

int main()
{
    // Nearest first, capped per layer, so a dense layer leaves room for the rest.
    {
        std::vector<WorldItems::Item> in;
        for (uint64_t i = 0; i < 50; ++i)
        {
            in.push_back(item(1, 100 + i, 10.0 + static_cast<double>(i)));
        }
        in.push_back(item(2, 7, 500.0));
        const auto out = WorldItems::pick(in, 20, 5);
        check(out.size() == 6, "5 of the dense layer + 1 other");
        check(out.front().key == 100 && out.back().key == 7, "nearest first");
        size_t labels = 0;
        for (const auto& it : out)
        {
            labels += it.label ? 1 : 0;
        }
        check(labels == 2 && out[0].label && !out[1].label && out[5].label, "one label per layer, on its nearest");
    }
    // Total cap; stable order for equal distances; empty input.
    {
        std::vector<WorldItems::Item> in;
        for (int i = 9; i >= 0; --i)
        {
            in.push_back(item(i, static_cast<uint64_t>(i) + 1, 100.0));
        }
        const auto out = WorldItems::pick(in, 3, 5);
        check(out.size() == 3 && out[0].key == 1 && out[2].key == 3, "total cap, ties by key");
        check(WorldItems::pick({}, 20, 5).empty(), "nothing in, nothing out");
    }
    // Height counts when known; unknown heights are level with the player.
    {
        WorldItems::Item it;
        it.x = 300.0;
        it.z = -40000.0;
        it.has_z = true;
        check(WorldItems::distance(it, 0, 0, 0) > 39999.0, "deep below is far");
        it.has_z = false;
        check(WorldItems::distance(it, 0, 0, 5000.0) == 300.0, "unknown height: flat distance");
    }
    // Underground points count only down there with them, in the same room.
    {
        using namespace WorldItems;
        check(!underground(INT32_MIN) && reachable(INT32_MIN, 0.0), "unknown height = surface");
        check(!underground(-13603) && underground(-36264), "deepest ore is surface, shallowest room is not");
        check(!reachable(-60000, -2000.0) && !reachable(-60000, 60000.0), "not from the surface or the sky");
        check(reachable(-60000, -61000.0) && reachable(-60000, -50000.0), "in the room with it");
        check(!reachable(-60000, -75000.0) && !reachable(-60000, -42000.0), "not from a room above or below");
        check(reachable(500, -60000.0), "surface points are never filtered");
    }
    // Markers out of view: 0 = up, 90 = right, 180 = down, -90 = left.
    {
        using namespace OffScreen;
        const auto close = [](double a, double b) { return std::abs(a - b) < 0.001; };
        // Facing +X (yaw 0): +Y is to the right. Facing +Y (yaw 90): -X is.
        check(close(turn(1, 0, 0), 0) && close(turn(0, 1, 0), 90) && close(turn(0, -1, 0), -90), "turn: facing +X");
        check(close(std::abs(turn(-1, 0, 0)), 180), "turn: behind");
        check(close(turn(0, 1, 90), 0) && close(turn(-1, 0, 90), 90), "turn: facing +Y");
        check(close(turn(1, 0, -270), turn(1, 0, 90)) && close(turn(1, 0, 450), turn(1, 0, 90)), "turn: any yaw");
        check(close(toward(5000, 540, 1920, 1080), 90) && close(toward(960, -900, 1920, 1080), 0), "toward an edge");
        check(in_view(960, 540, 1920, 1080) && !in_view(10, 540, 1920, 1080) && !in_view(960, 1075, 1920, 1080),
              "in view");
        const Vec below = ring(180, 1920, 1080), right = ring(90, 1920, 1080);
        check(close(below.x, 960) && below.y > 800 && below.y < 1080, "behind = bottom middle");
        check(close(right.y, 540) && right.x > 1500 && right.x < 1920, "right = right side");

        check(spread({}, 14).empty() && spread({33}, 14)[0] == 33, "none or one: unchanged");
        const auto apart = spread({-90, 0, 90}, 14);
        check(close(apart[0], -90) && close(apart[1], 0) && close(apart[2], 90), "already apart: unchanged");
        const auto same = spread({50, 50, 50}, 14);
        check(close(same[0], 36) && close(same[1], 50) && close(same[2], 64), "same direction: fans out in order");
        // Straight behind, on both sides of the +-180 seam: 4 degrees apart, not 356.
        const auto seam = spread({178, -178}, 14);
        const Vec l = ring(seam[1], 1920, 1080), r = ring(seam[0], 1920, 1080);
        check(close(std::abs(std::remainder(seam[0] - seam[1], 360.0)), 14) && l.x < r.x, "across the seam");
        for (const auto& in : {std::vector<double>{10, 12, 13, 40, 41, 170, -175, -178},
                               std::vector<double>(8, 180.0), std::vector<double>(16, -90.0)})
        {
            auto out = spread(in, 14);
            for (size_t i = 0; i < out.size(); ++i)
            {
                for (size_t j = 0; j < i; ++j)
                {
                    check(std::abs(std::remainder(out[i] - out[j], 360.0)) > 13.999, "no overlap");
                }
            }
        }
    }
    // Which spawn point a Pal came from: area 1 can spawn it, area 2 cannot.
    {
        using SpawnTell::owner;
        using Points = std::vector<SpawnTell::Point>;
        const auto can = [](uint32_t area) { return area == 1; };
        check(owner(Points{{0, 0, 0, 1}}, 2000, 0, 0, can) == 0, "near its point");
        check(owner(Points{{0, 0, 0, 1}}, 3500, 0, 0, can) == -1, "wandered too far");
        check(owner(Points{{0, 0, 0, 2}}, 100, 0, 0, can) == -1, "a point that cannot spawn it");
        check(owner(Points{{0, 0, 0, 2}, {1500, 0, 0, 1}}, 100, 0, 0, can) == 1, "skips one that cannot");
        check(owner(Points{{0, 0, 0, 1}, {2500, 0, 0, 1}}, 1200, 0, 0, can) == SpawnTell::kUnclear,
              "between two: unclear");
        check(owner(Points{{2500, 0, 0, 1}, {0, 0, 0, 1}}, 500, 0, 0, can) == 1, "clearly the nearer one");
        check(owner(Points{{0, 0, 0, 1}, {0, 0, 0, 1}}, 0, 0, 0, can) == 0, "one point listed twice");
        check(owner(Points{{0, 0, 0, 1}, {0, 0, 0, 3}}, 0, 0, 0, [](uint32_t) { return true; }) ==
                  SpawnTell::kUnclear,
              "two areas on one spot: unclear");
        check(owner(Points{{0, 0, 0, 1}, {5800, 0, 0, 1}}, 2900, 0, 0, can) == SpawnTell::kUnclear, "a rival just out of reach counts");
        check(owner(Points{{0, 0, 0, 1}}, 100, 0, 2500, can) == -1, "flying over it");
        check(owner(Points{}, 0, 0, 0, can) == -1, "no points");
    }
    // The height tables line up with the points they belong to.
    check(std::size(Data::kLayerZ) == std::size(Data::kLayers), "one height table per layer");
    check(std::size(Data::kNoteZ) == std::size(Data::kNotes), "one height per note");
    for (const auto z : Data::kNoteZ)
    {
        check(z != INT32_MIN, "every note has a height");
    }
    size_t total = 0, known = 0;
    bool lotus_seen = false;
    size_t dungeon_only = 0;
    for (size_t l = 0; l < std::size(Data::kLayers); ++l)
    {
        const auto& layer = Data::kLayers[l];
        check(Data::kLayerZ[l].count == layer.count, "height count = point count");
        const bool lotus = std::wcscmp(layer.key, L"Lotus") == 0;
        const bool coin = std::wcscmp(layer.key, L"DogCoin") == 0;
        size_t surface = 0;
        for (size_t i = 0; i < layer.count; ++i)
        {
            surface += WorldItems::underground(Data::kLayerZ[l].z[i]) ? 0 : 1;
        }
        check((surface == 0) == (lotus || coin), "Life Lotus and Dog Coin, and only they, have no surface points");
        dungeon_only += surface == 0 ? 1 : 0;
        lotus_seen = lotus_seen || lotus;
        for (size_t i = 0; i < layer.count; ++i)
        {
            const int32_t z = Data::kLayerZ[l].z[i];
            ++total;
            known += z != INT32_MIN ? 1 : 0;
            if (lotus)
            {
                // All of them are in dungeon interiors: never in reach from the surface above.
                WorldItems::Item it;
                it.x = layer.points[i].x;
                it.y = layer.points[i].y;
                it.z = z;
                it.has_z = z != INT32_MIN;
                check(it.has_z && WorldItems::distance(it, it.x, it.y, -2000.0) > 15000.0,
                      "lotus not shown from the surface");
            }
        }
    }
    check(lotus_seen, "lotus layer found");
    check(dungeon_only == 2, "both dungeon-only layers found");
    std::printf("heights known: %zu of %zu\n", known, total);
    check(known * 100 > total * 99, "over 99% of points have a height");
    std::puts("OK");
    return 0;
}
