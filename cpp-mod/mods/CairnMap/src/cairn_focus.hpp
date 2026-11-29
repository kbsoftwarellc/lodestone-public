// Lodestone -- focus mode: one target, the way in to it, and what to tell the player
// (pure, no engine deps).
#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <istream>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

namespace CairnMap::Focus
{
    // A hint for a target that is hard to get to. Only what the game data or a guide
    // says; an actual way in is a place someone stood (see WayIn).
    struct Tip
    {
        int32_t x, y;
        const wchar_t* text;
    };
    inline constexpr Tip kTips[] = {
        // Exp Bonus, desert (map 503, 359): wild Pals spawn 8-27 m below it to the N, NW and
        // SW, and on the plateau 74-89 m above. The cavern is from one guide.
        {40790, 388870,
         L"Under the plateau: stay low. One guide: from PIDF Tower Entrance go west downhill to an open cavern."},
        // Exp Bonus, snow (map -145, 618): nearby wild Pals all spawn 80+ m below it.
        {159960, 91220, L"High up. Guides: in or on the tallest tower at the north edge."},
    };

    inline auto tip_for(double x, double y) -> const wchar_t*
    {
        for (const auto& t : kTips)
        {
            if (std::abs(t.x - x) < 2.0 && std::abs(t.y - y) < 2.0)
            {
                return t.text;
            }
        }
        return nullptr;
    }

    // Where the player stood when they saved "this is the way in" to the target at tx,ty.
    struct WayIn
    {
        double tx = 0, ty = 0;
        double x = 0, y = 0, z = 0;
    };

    inline auto find_way_in(const std::vector<WayIn>& all, double tx, double ty) -> const WayIn*
    {
        for (const auto& w : all)
        {
            if (std::abs(w.tx - tx) < 2.0 && std::abs(w.ty - ty) < 2.0)
            {
                return &w;
            }
        }
        return nullptr;
    }

    inline constexpr double kRemoveUU = 1500.0;   // saving again this close removes it

    // Save the spot (one per target), or remove it when it is already saved right here.
    // Returns true when the target has a way in afterwards.
    inline auto save_way_in(std::vector<WayIn>& all, const WayIn& w) -> bool
    {
        for (size_t i = 0; i < all.size(); ++i)
        {
            if (std::abs(all[i].tx - w.tx) < 2.0 && std::abs(all[i].ty - w.ty) < 2.0)
            {
                const double dx = all[i].x - w.x, dy = all[i].y - w.y, dz = all[i].z - w.z;
                if (std::sqrt(dx * dx + dy * dy + dz * dz) < kRemoveUU)
                {
                    all.erase(all.begin() + static_cast<std::ptrdiff_t>(i));
                    return false;
                }
                all[i] = w;
                return true;
            }
        }
        all.push_back(w);
        return true;
    }

    // "target-x target-y x y z" per line, world units. Lines that do not parse are skipped,
    // so a file someone edited or sent cannot break the rest.
    inline auto read_ways_in(std::wistream& in) -> std::vector<WayIn>
    {
        std::vector<WayIn> out;
        std::wstring line;
        while (std::getline(in, line))
        {
            WayIn w;
            std::wistringstream row(line);
            if (!(row >> w.tx >> w.ty >> w.x >> w.y >> w.z))
            {
                continue;
            }
            bool sane = true;
            for (double v : {w.tx, w.ty, w.x, w.y, w.z})
            {
                sane = sane && v == v && std::abs(v) < 1.0e7;
            }
            if (sane && !find_way_in(out, w.tx, w.ty))
            {
                out.push_back(w);
            }
        }
        return out;
    }

    inline auto write_ways_in(std::wostream& out, const std::vector<WayIn>& all) -> void
    {
        out << L"# Lodestone: the way in to a target, saved with F4 in focus mode. World units:\n";
        out << L"# target-x target-y x y z\n";
        for (const auto& w : all)
        {
            wchar_t buf[160];
            std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%.0f %.0f %.0f %.0f %.0f\n", w.tx, w.ty, w.x, w.y,
                          w.z);
            out << buf;
        }
    }

    inline constexpr double kArriveUU = 1500.0;    // 15 m from the way in: on to the target
    inline constexpr double kLeaveUU = 15000.0;    // 150 m from both: start over at the way in

    // Has the player been to the way in? How close the TARGET is never counts: it can be
    // 20 m away through solid rock.
    inline auto passed_way_in(bool passed, double to_way_in, double to_target) -> bool
    {
        if (to_way_in <= kArriveUU)
        {
            return true;
        }
        return passed && !(to_way_in > kLeaveUU && to_target > kLeaveUU);
    }

    // `deg` = how far to turn, clockwise (see OffScreen::turn).
    inline auto turn_text(double deg) -> const wchar_t*
    {
        deg = std::remainder(deg, 360.0);
        const double a = std::abs(deg);
        if (a <= 12.0)
        {
            return L"straight ahead";
        }
        if (a >= 150.0)
        {
            return L"behind you";
        }
        if (a <= 50.0)
        {
            return deg > 0 ? L"slightly right" : L"slightly left";
        }
        return deg > 0 ? L"to your right" : L"to your left";
    }

    // "240 m, to your right, 35 m up". Right over or under it, a turn means nothing.
    inline auto guide_text(double flat_uu, double dz_uu, bool has_z, bool has_yaw, double turn_deg) -> std::wstring
    {
        const double dz = has_z ? dz_uu : 0.0;
        wchar_t buf[48];
        std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), L"%.0f m",
                      std::sqrt(flat_uu * flat_uu + dz * dz) / 100.0);
        std::wstring out = buf;
        if (has_yaw && flat_uu > 500.0)
        {
            out += L", ";
            out += turn_text(turn_deg);
        }
        if (std::abs(dz) >= 300.0)
        {
            std::swprintf(buf, sizeof(buf) / sizeof(buf[0]), dz > 0 ? L", %.0f m up" : L", %.0f m down",
                          std::abs(dz) / 100.0);
            out += buf;
        }
        return out;
    }

    // Something to choose from. off = how far from where you point (middle of the screen,
    // mouse); out of reach when above its own limit.
    struct Choice
    {
        double off = 0, limit = 0;
        double dist = 0;   // breaks a tie: the nearer one is the one drawn on top
    };

    // Index of the choice pointed at, or -1.
    inline auto pick(const std::vector<Choice>& all) -> int
    {
        int best = -1;
        for (size_t i = 0; i < all.size(); ++i)
        {
            const Choice& c = all[i];
            if (!(c.off <= c.limit))   // also drops NaN
            {
                continue;
            }
            if (best < 0 || c.off < all[best].off || (c.off == all[best].off && c.dist < all[best].dist))
            {
                best = static_cast<int>(i);
            }
        }
        return best;
    }
} // namespace CairnMap::Focus
