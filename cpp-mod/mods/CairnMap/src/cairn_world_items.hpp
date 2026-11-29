// Lodestone -- which nearby items get an in-world marker (pure, no engine deps).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace CairnMap::WorldItems
{
    // Dungeon interiors are rooms far below the world (z -36k..-80k; the lowest surface
    // point is about -14k). Their x,y say nothing about which entrance leads there: the
    // same rooms repeat all over the map, no nearer to an entrance than any other spot.
    inline constexpr int32_t kUndergroundZ = -15000;
    inline constexpr double kRoomHeight = 10000.0;   // rooms can be stacked: 100 m up or down

    // INT32_MIN = height not known, taken as surface.
    constexpr auto underground(int32_t z) -> bool
    {
        return z != INT32_MIN && z < kUndergroundZ;
    }

    // Can a player at height pz be in the same place as this point? Always yes for a
    // surface point; an underground one only counts down there with it.
    constexpr auto reachable(int32_t z, double pz) -> bool
    {
        return !underground(z) || (z - pz <= kRoomHeight && pz - z <= kRoomHeight);
    }

    struct Item
    {
        int layer = 0;
        uint64_t key = 0;        // same item = same key from one refresh to the next
        double x = 0, y = 0, z = 0;
        bool has_z = false;      // false: height unknown, drawn level with the player
        const wchar_t* icon = nullptr;
        float r = 1, g = 1, b = 1, a = 1;
        double dist = 0;
        bool label = false;      // nearest of its layer: name + distance under the icon
    };

    // Distance in 3-D when the height is known, so something deep under the player (cave
    // and dungeon interiors sit at z -40k..-80k) is far away, not "here".
    inline auto distance(const Item& it, double px, double py, double pz) -> double
    {
        const double dx = it.x - px, dy = it.y - py, dz = it.has_z ? it.z - pz : 0.0;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    // The nearest `max_total` of `items` (dist already set), at most `per_layer` of one
    // layer so a dense field cannot crowd the rest out. Nearest first.
    inline auto pick(std::vector<Item> items, size_t max_total, size_t per_layer) -> std::vector<Item>
    {
        std::sort(items.begin(), items.end(), [](const Item& l, const Item& r) {
            return l.dist != r.dist ? l.dist < r.dist : l.key < r.key;
        });
        std::unordered_map<int, size_t> used;
        std::vector<Item> out;
        for (auto& it : items)
        {
            if (out.size() >= max_total)
            {
                break;
            }
            size_t& n = used[it.layer];
            if (n >= per_layer)
            {
                continue;
            }
            it.label = n == 0;
            ++n;
            out.push_back(it);
        }
        return out;
    }
} // namespace CairnMap::WorldItems
