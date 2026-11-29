// Lodestone -- where the icon of something out of view goes (pure, no engine deps).
//
// It sits on an oval ring around the middle of the screen, on the side you have to turn
// to: right = turn right, bottom = behind you. Angles are degrees clockwise from
// straight up on the screen, so 90 = right, 180 = down, -90 = left.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numeric>
#include <vector>

namespace CairnMap::OffScreen
{
    inline constexpr double kPi = 3.14159265358979323846;
    inline constexpr double kRingX = 0.36;       // ring half-size, share of the screen size
    inline constexpr double kRingY = 0.34;
    inline constexpr double kEdge = 24.0;        // closer to the edge than this = out of view
    inline constexpr double kSeparation = 14.0;  // degrees between two icons on the ring

    struct Vec
    {
        double x = 0, y = 0;
    };

    inline auto in_view(double x, double y, double w, double h) -> bool
    {
        return x >= kEdge && y >= kEdge && x <= w - kEdge && y <= h - kEdge;
    }

    // In front of the camera but past a screen edge: straight toward it from the middle.
    inline auto toward(double x, double y, double w, double h) -> double
    {
        return std::atan2(x - w / 2.0, -(y - h / 2.0)) * 180.0 / kPi;
    }

    // Behind the camera there is no screen position: use how far to turn. Unreal's yaw
    // turns clockwise from +X toward +Y. (dx, dy) = target minus player.
    inline auto turn(double dx, double dy, double yaw_deg) -> double
    {
        const double c = std::cos(yaw_deg * kPi / 180.0), s = std::sin(yaw_deg * kPi / 180.0);
        return std::atan2(dy * c - dx * s, dx * c + dy * s) * 180.0 / kPi;
    }

    inline auto ring(double angle, double w, double h) -> Vec
    {
        const double a = angle * kPi / 180.0;
        return {w / 2.0 + w * kRingX * std::sin(a), h / 2.0 - h * kRingY * std::cos(a)};
    }

    // Move angles apart until neighbours are `sep` degrees from each other, changing them
    // as little as possible and keeping their order. Equal angles keep their input order.
    // Results can be past +-180 (fine for ring()).
    inline auto spread(const std::vector<double>& angles, double sep) -> std::vector<double>
    {
        const size_t n = angles.size();
        if (n < 2)
        {
            return angles;
        }
        sep = std::min(sep, 360.0 / static_cast<double>(n));
        std::vector<size_t> order(n);
        std::iota(order.begin(), order.end(), size_t{0});
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return angles[a] < angles[b]; });
        // Cut the circle at its widest gap and work along the line from there.
        size_t cut = 0;
        double widest = -1.0;
        for (size_t k = 0; k < n; ++k)
        {
            const double before = k ? angles[order[k - 1]] : angles[order[n - 1]] - 360.0;
            if (angles[order[k]] - before > widest)
            {
                widest = angles[order[k]] - before;
                cut = k;
            }
        }
        // Least-squares fit (pool adjacent violators) of angle - k * sep, non-decreasing.
        struct Block
        {
            double sum;
            size_t count;
        };
        std::vector<Block> blocks;
        for (size_t k = 0; k < n; ++k)
        {
            const size_t o = (cut + k) % n;
            const double a = angles[order[o]] + (cut + k >= n ? 360.0 : 0.0);
            blocks.push_back({a - static_cast<double>(k) * sep, 1});
            while (blocks.size() > 1)
            {
                const Block& last = blocks.back();
                Block& prev = blocks[blocks.size() - 2];
                if (prev.sum / static_cast<double>(prev.count) <= last.sum / static_cast<double>(last.count))
                {
                    break;
                }
                prev = {prev.sum + last.sum, prev.count + last.count};
                blocks.pop_back();
            }
        }
        std::vector<double> out(n);
        size_t k = 0;
        for (const Block& b : blocks)
        {
            for (size_t i = 0; i < b.count; ++i, ++k)
            {
                out[order[(cut + k) % n]] = b.sum / static_cast<double>(b.count) + static_cast<double>(k) * sep;
            }
        }
        return out;
    }
} // namespace CairnMap::OffScreen
