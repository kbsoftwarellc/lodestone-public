// Lodestone -- is there still something at a fixed spot? (pure, no engine deps)
//
// Treasure chests come from a fixed list of spots. A looted chest is removed and comes
// back some time later, so its icon has to go and come back with it. The game does not
// tell a client when one is due, so this goes by what is loaded around the player -- and
// "not loaded" must never be taken for "gone".
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace CairnMap::Spots
{
    // Distances are 3-D, in world units (100 = 1 m). Times are in ms, any fixed clock.
    inline constexpr double kNear = 4000.0;        // 40 m
    inline constexpr double kMaxReach = 10000.0;   // 100 m
    inline constexpr double kProof = 8000.0;       // 80 m
    inline constexpr double kSane = 30000.0;       // 300 m: farther = left over from a teleport
    inline constexpr int64_t kSeenSettle = 500;    // it was here and is not any more
    inline constexpr int64_t kNewSettle = 3000;    // never seen here: give it time to load

    enum class Change
    {
        None,
        Gone,
        Back
    };

    class Tracker
    {
      public:
        // One look at a spot. `present`: there is one there right now. `dist`: player to
        // spot. `walked`: when the scan that listed what is loaded STARTED; a scan from
        // before the spot went empty proves nothing.
        auto update(int spot, bool present, double dist, int64_t now, int64_t walked) -> Change
        {
            if (present)
            {
                if (dist <= kSane)
                {
                    m_far = std::max(m_far, dist);
                }
                Spot& s = m_spots[spot];
                const bool back = s.gone;
                s = Spot{};
                s.seen = true;
                return back ? Change::Back : Change::None;
            }
            const auto it = m_spots.find(spot);
            if (it != m_spots.end() && it->second.gone)
            {
                return Change::None;
            }
            const bool seen = it != m_spots.end() && it->second.seen;
            if (!(dist <= reach(seen)))
            {
                if (it != m_spots.end())
                {
                    it->second.missing = -1;   // too far to tell: start over next time
                    it->second.asked = false;
                }
                return Change::None;
            }
            Spot& s = m_spots[spot];
            if (s.missing < 0)
            {
                s.missing = now;
                return Change::None;
            }
            const int64_t ready = s.missing + (seen ? kSeenSettle : kNewSettle);
            if (walked >= ready)
            {
                s.gone = true;
                return Change::Gone;
            }
            if (now >= ready && !s.asked)
            {
                s.asked = true;
                m_want_walk = true;
            }
            return Change::None;
        }

        // How close counts as "would see it if it were there". One that was seen here:
        // 40 m, or up to 100 m when others show at twice that. Never seen here: 40 m, and
        // only once another one has shown from 80 m, which proves the scan works.
        auto reach(bool seen) const -> double
        {
            if (seen)
            {
                return std::max(kNear, std::min(m_far * 0.5, kMaxReach));
            }
            return m_far >= kProof ? kNear : -1.0;
        }

        auto gone(int spot) const -> bool
        {
            const auto it = m_spots.find(spot);
            return it != m_spots.end() && it->second.gone;
        }
        auto gone_count() const -> size_t
        {
            size_t n = 0;
            for (const auto& [spot, s] : m_spots)
            {
                n += s.gone ? 1 : 0;
            }
            return n;
        }
        // Anything remembered about this spot (so it needs updating even from far away)?
        auto known(int spot) const -> bool
        {
            return m_spots.contains(spot);
        }
        auto farthest() const -> double
        {
            return m_far;
        }
        // A spot is ready to judge and needs a scan now. Asked once per spot.
        auto take_want_walk() -> bool
        {
            return std::exchange(m_want_walk, false);
        }
        // Not looking for a while (layer off, loading): what is gone stays gone, but an
        // empty spot starts its wait over.
        auto pause() -> void
        {
            for (auto& [spot, s] : m_spots)
            {
                s.missing = -1;
                s.asked = false;
            }
            m_want_walk = false;
        }
        // Another world: nothing seen there means anything here.
        auto clear() -> void
        {
            *this = Tracker{};
        }

      private:
        struct Spot
        {
            bool seen = false;
            bool gone = false;
            bool asked = false;
            int64_t missing = -1;   // empty, and close enough to tell, since
        };
        std::unordered_map<int, Spot> m_spots;
        double m_far = 0.0;   // farthest one seen at its spot
        bool m_want_walk = false;
    };
} // namespace CairnMap::Spots
