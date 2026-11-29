// Lodestone -- hunting grounds: the few places where the most species you still need can
// spawn (pure, no engine deps).
//
// Marking every spot that can spawn one of them does not work: 65 needed species meant
// 3,212 spots. One place often serves several, so pick circles instead: first the one
// that covers the most needed species, then the one that covers the most of the rest...
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace CairnMap::Hunt
{
    inline constexpr double kRadius = 30000.0;      // 300 m around a stop
    inline constexpr double kMinExpected = 0.5;     // fewer than this per sweep does not count
    inline constexpr double kCenterCell = 5000.0;   // one candidate centre per 50 m square
    inline constexpr size_t kMaxStops = 8;

    // How likely an area's spot is to spawn a species: its weight / the area's weight.
    // `by_day` is the part that does not need night.
    struct Share
    {
        int species = 0;
        double any = 0, by_day = 0;
    };
    struct Point
    {
        double x = 0, y = 0, z = 0;
        int area = 0;
    };
    // The game's spawn tables, boiled down. Normal field spots only: no bosses (one Pal,
    // not a place to hunt), no dungeons (their spots sit on the cave entrance).
    struct World
    {
        std::vector<Point> points;
        std::vector<std::vector<Share>> areas;
        size_t species = 0;
    };

    enum class Want : uint8_t
    {
        No,
        Last,    // needed, but it can be bred from Pals you hold
        First
    };

    struct Found
    {
        int species = 0;
        double expected = 0;   // how many, if every spot in the circle spawns once
        bool night = false;    // only at night
    };
    struct Stop
    {
        double x = 0, y = 0, z = 0;
        std::vector<Found> found;   // every needed species here, best first
    };

    // Points by square, so a circle only looks at the ones near it. Holds only points
    // whose area has something wanted.
    class Grid
    {
      public:
        Grid(const World& w, std::vector<Want> want) : m_world(w), m_want(std::move(want))
        {
            std::vector<char> useful(w.areas.size(), 0);
            for (size_t a = 0; a < w.areas.size(); ++a)
            {
                for (const Share& s : w.areas[a])
                {
                    useful[a] = useful[a] || wanted(s.species);
                }
            }
            for (size_t i = 0; i < w.points.size(); ++i)
            {
                const int area = w.points[i].area;
                if (area >= 0 && static_cast<size_t>(area) < useful.size() && useful[area])
                {
                    m_cells[key(cell(w.points[i].x, kRadius), cell(w.points[i].y, kRadius))].push_back(i);
                    m_useful.push_back(i);
                }
            }
        }

        // The needed species in the circle around x,y, wanted-first ones first, then most
        // expected first.
        auto at(double x, double y) const -> std::vector<Found>
        {
            std::unordered_map<int, size_t> spots;   // area -> how many of its spots are inside
            const int64_t cx = cell(x, kRadius), cy = cell(y, kRadius);
            for (int64_t gx = cx - 1; gx <= cx + 1; ++gx)
            {
                for (int64_t gy = cy - 1; gy <= cy + 1; ++gy)
                {
                    const auto it = m_cells.find(key(gx, gy));
                    if (it == m_cells.end())
                    {
                        continue;
                    }
                    for (size_t i : it->second)
                    {
                        const Point& p = m_world.points[i];
                        if ((p.x - x) * (p.x - x) + (p.y - y) * (p.y - y) <= kRadius * kRadius)
                        {
                            ++spots[p.area];
                        }
                    }
                }
            }
            std::unordered_map<int, std::pair<double, double>> sum;   // species -> any, by day
            for (const auto& [area, n] : spots)
            {
                for (const Share& s : m_world.areas[static_cast<size_t>(area)])
                {
                    if (wanted(s.species))
                    {
                        auto& e = sum[s.species];
                        e.first += s.any * static_cast<double>(n);
                        e.second += s.by_day * static_cast<double>(n);
                    }
                }
            }
            std::vector<Found> out;
            for (const auto& [species, e] : sum)
            {
                if (e.first >= kMinExpected)
                {
                    out.push_back({species, e.first, e.second <= 0.0});
                }
            }
            std::sort(out.begin(), out.end(), [&](const Found& a, const Found& b) {
                const Want wa = m_want[static_cast<size_t>(a.species)], wb = m_want[static_cast<size_t>(b.species)];
                if (wa != wb)
                {
                    return wa > wb;
                }
                return a.expected != b.expected ? a.expected > b.expected : a.species < b.species;
            });
            return out;
        }

        auto useful() const -> const std::vector<size_t>&
        {
            return m_useful;
        }
        auto wanted(int species) const -> bool
        {
            return species >= 0 && static_cast<size_t>(species) < m_want.size() &&
                   m_want[static_cast<size_t>(species)] != Want::No;
        }
        static auto cell(double v, double size) -> int64_t
        {
            return static_cast<int64_t>(std::floor(v / size));
        }
        static auto key(int64_t gx, int64_t gy) -> uint64_t
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(gx)) << 32) | static_cast<uint32_t>(gy);
        }

      private:
        const World& m_world;
        std::vector<Want> m_want;   // a copy: callers pass temporaries
        std::unordered_map<uint64_t, std::vector<size_t>> m_cells;
        std::vector<size_t> m_useful;
    };

    // The stops, the one that adds the most needed species first. Species that can be bred
    // only break ties, until nothing else is left to cover.
    inline auto plan(const World& w, const std::vector<Want>& want, size_t max_stops = kMaxStops)
        -> std::vector<Stop>
    {
        const Grid grid(w, want);
        std::vector<Stop> all;
        std::unordered_set<uint64_t> seen;
        for (size_t i : grid.useful())
        {
            const Point& p = w.points[i];
            if (!seen.insert(Grid::key(Grid::cell(p.x, kCenterCell), Grid::cell(p.y, kCenterCell))).second)
            {
                continue;
            }
            Stop s{p.x, p.y, p.z, grid.at(p.x, p.y)};
            if (!s.found.empty())
            {
                all.push_back(std::move(s));
            }
        }
        std::vector<char> covered(want.size(), 0);
        std::vector<Stop> out;
        while (out.size() < max_stops)
        {
            const Stop* best = nullptr;
            size_t best_first = 0, best_last = 0;
            double best_sum = 0.0;
            for (const Stop& s : all)
            {
                size_t first = 0, last = 0;
                double sum = 0.0;
                for (const Found& f : s.found)
                {
                    const auto sp = static_cast<size_t>(f.species);
                    if (!covered[sp])
                    {
                        ++(want[sp] == Want::First ? first : last);
                        sum += f.expected;
                    }
                }
                const bool better = first != best_first ? first > best_first
                                    : last != best_last ? last > best_last
                                                        : sum > best_sum;
                if (first + last > 0 && (!best || better))
                {
                    best = &s;
                    best_first = first;
                    best_last = last;
                    best_sum = sum;
                }
            }
            if (!best)
            {
                break;
            }
            for (const Found& f : best->found)
            {
                covered[static_cast<size_t>(f.species)] = 1;
            }
            out.push_back(*best);
        }
        return out;
    }

    // The names PalBreed's plan.txt says can be bred right now: a "#no Name  n/5 ..." line
    // whose first route (the easiest) is one pair. "A + B -> C, then ..." needs another
    // Pal first, and "no route ..." or "parent pairs ..." is not a route at all.
    inline auto breedable(std::istream& in) -> std::unordered_set<std::wstring>
    {
        std::unordered_set<std::wstring> out;
        std::string line, name;
        while (std::getline(in, line))
        {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            {
                line.pop_back();
            }
            if (line.starts_with("#"))
            {
                name.clear();
                const size_t from = line.find(' '), to = line.find("  ", from == std::string::npos ? 0 : from + 1);
                if (from != std::string::npos && to != std::string::npos)
                {
                    name = line.substr(from + 1, to - from - 1);
                }
            }
            else if (!name.empty() && line.starts_with("    "))
            {
                if (line.find(" + ") != std::string::npos && line.find("->") == std::string::npos &&
                    !line.starts_with("    no route") && !line.starts_with("    parent pairs"))
                {
                    out.insert(std::wstring(name.begin(), name.end()));
                }
                name.clear();   // only the first line under a name counts
            }
        }
        return out;
    }
} // namespace CairnMap::Hunt
