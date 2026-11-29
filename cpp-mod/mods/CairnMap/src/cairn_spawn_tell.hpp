// Lodestone -- which spawn point a wild Pal came from (pure, no engine deps).
//
// A spawn point rolls ONE group from its area's list, so another Pal standing at a
// tracked Pal's point means that point rolled something else this time. The game keeps
// each Pal's spawn location on the server only, so on a client it has to be worked out
// from where the Pal is -- and Pals wander, so anything unclear is no answer.
#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace CairnMap::SpawnTell
{
    struct Point
    {
        double x = 0, y = 0, z = 0;
        uint32_t area = 0;   // SpawnerName
    };

    inline constexpr double kReach = 3000.0;    // 30 m from its point, at most
    inline constexpr double kHeight = 2000.0;   // 20 m up or down (flyers, cliffs)
    inline constexpr double kMargin = 1000.0;   // the next possible point is 10 m farther

    inline constexpr double kSameSpot = 100.0;  // one point listed twice

    inline constexpr int kNone = -1;      // no point near that can spawn it
    inline constexpr int kUnclear = -2;   // could be from either of two

    // Index of the point in `pts` that this Pal clearly came from, else kNone / kUnclear.
    // `can_spawn(area)` says whether an area's list has the Pal at all.
    template <typename CanSpawn>
    auto owner(const std::vector<Point>& pts, double x, double y, double z, CanSpawn&& can_spawn) -> int
    {
        struct Near
        {
            size_t i;
            double d;
        };
        std::vector<Near> found;
        size_t best = 0;   // index into found
        for (size_t i = 0; i < pts.size(); ++i)
        {
            const Point& p = pts[i];
            const double d = std::hypot(p.x - x, p.y - y);
            if (d >= kReach + kMargin || std::abs(p.z - z) > kHeight || !can_spawn(p.area))
            {
                continue;
            }
            found.push_back({i, d});
            if (d < found[best].d)
            {
                best = found.size() - 1;
            }
        }
        if (found.empty() || found[best].d > kReach)
        {
            return kNone;
        }
        const Point& b = pts[found[best].i];
        for (const Near& n : found)
        {
            const Point& p = pts[n.i];
            const bool same = p.area == b.area && std::hypot(p.x - b.x, p.y - b.y) < kSameSpot;
            if (!same && n.d - found[best].d < kMargin)
            {
                return kUnclear;
            }
        }
        return static_cast<int>(found[best].i);
    }
} // namespace CairnMap::SpawnTell
