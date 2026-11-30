// Native unit test for "is the chest still there" (no engine).
#include "../mods/CairnMap/src/cairn_data.hpp"
#include "../mods/CairnMap/src/cairn_spots.hpp"

#include <cstdio>
#include <cstdlib>
#include <cwchar>

using namespace CairnMap;
using Spots::Change;

static void check(bool ok, const char* what)
{
    if (!ok)
    {
        std::printf("FAIL: %s\n", what);
        std::exit(1);
    }
}

int main()
{
    {
        // Looted: seen, then removed next to the player, and a newer scan agrees.
        Spots::Tracker t;
        check(t.update(1, true, 300, 1000, 900) == Change::None && !t.gone(1), "there");
        check(t.update(1, false, 300, 2000, 900) == Change::None, "just vanished: wait");
        check(t.update(1, false, 300, 2400, 2100) == Change::None, "scan from before the wait is up");
        check(!t.take_want_walk(), "too early to ask for a scan");
        check(t.update(1, false, 300, 2600, 2100) == Change::None && t.take_want_walk(), "asks for a scan");
        check(t.update(1, false, 300, 2700, 2100) == Change::None && !t.take_want_walk(), "asks only once");
        check(t.update(1, false, 300, 2900, 2650) == Change::Gone && t.gone(1), "gone after a fresh scan");
        check(t.update(1, false, 300, 3000, 2950) == Change::None, "reported once");
        // It stays hidden however far away the player goes, until one is there again.
        check(t.update(1, false, 900000, 9000000, 8999999) == Change::None && t.gone(1), "stays gone far away");
        check(t.update(1, true, 15000, 9100000, 9099999) == Change::Back && !t.gone(1), "back when it respawns");
        check(t.gone_count() == 0, "none left hidden");
        // ... and can be looted again.
        t.update(1, false, 300, 9200000, 9199000);
        check(t.update(1, false, 300, 9201000, 9200900) == Change::Gone && t.gone_count() == 1, "looted again");
    }
    {
        // Leaving is not looting: it unloads far away.
        Spots::Tracker t;
        t.update(1, true, 500, 0, 0);
        for (int64_t now = 1000; now < 60000; now += 250)
        {
            check(t.update(1, false, 20000, now, now - 10) == Change::None, "unloaded far away is not gone");
        }
        check(!t.gone(1) && !t.take_want_walk(), "and asks for nothing");
        // Flew off while it was being removed: hidden on the way back.
        check(t.update(1, false, 3000, 70000, 69990) == Change::None, "back near the spot: wait again");
        check(t.update(1, false, 3000, 71000, 70900) == Change::Gone, "then it is gone");
    }
    {
        // A moment out of reach starts the wait over.
        Spots::Tracker t;
        t.update(1, true, 500, 0, 0);
        t.update(1, false, 500, 1000, 0);
        t.update(1, false, 50000, 1200, 0);
        check(t.update(1, false, 500, 5000, 4990) == Change::None, "wait started over");
        // So does a flicker back.
        t.update(1, true, 500, 5100, 5000);
        check(t.update(1, false, 500, 9000, 8990) == Change::None, "flicker starts over too");
    }
    {
        // Never seen here: nothing is hidden until a chest has shown from far enough away.
        Spots::Tracker t;
        for (int64_t now = 0; now < 60000; now += 250)
        {
            check(t.update(7, false, 100, now, now) == Change::None, "no proof the scan works: keep it");
        }
        t.update(2, true, 5000, 60000, 60000);
        check(t.update(7, false, 100, 60250, 60250) == Change::None && t.reach(false) < 0, "50 m is not proof");
        t.update(2, true, 500000, 60500, 60500);
        check(t.farthest() == 5000, "a leftover 5 km away is not proof either");
        t.update(2, true, 8500, 61000, 61000);
        check(t.reach(false) == Spots::kNear, "85 m is");
        check(t.update(7, false, 5000, 62000, 62000) == Change::None && !t.known(7), "only within 40 m");
        check(t.update(7, false, 3000, 63000, 63000) == Change::None, "arrived: wait");
        check(t.update(7, false, 3000, 65000, 64900) == Change::None, "2 s is too early");
        check(t.update(7, false, 3000, 66200, 66100) == Change::Gone, "3 s and a new scan: empty");
    }
    {
        // The reach for a seen one grows with what has been seen, up to 100 m.
        Spots::Tracker t;
        check(t.reach(true) == Spots::kNear, "40 m to begin with");
        t.update(1, true, 14000, 0, 0);
        check(t.reach(true) == 7000, "half the farthest");
        t.update(1, true, 29000, 0, 0);
        check(t.reach(true) == Spots::kMaxReach, "never more than 100 m");
    }
    {
        // Layer off: no time passes. Another world: forget all of it.
        Spots::Tracker t;
        t.update(1, true, 500, 0, 0);
        t.update(1, false, 500, 1000, 0);
        t.pause();
        check(t.update(1, false, 500, 99000, 98990) == Change::None, "waits again after a pause");
        check(t.update(1, false, 500, 99600, 99550) == Change::Gone, "then gone");
        t.pause();
        check(t.gone(1), "a pause keeps what is gone");
        t.clear();
        check(!t.gone(1) && t.farthest() == 0 && !t.known(1), "another world starts clean");
    }
    {
        // Chests are told apart by position: the data must keep them well apart.
        const Data::Layer* chests = nullptr;
        for (const auto& l : Data::kLayers)
        {
            chests = std::wcscmp(l.key, L"Chest") == 0 ? &l : chests;
        }
        check(chests && chests->count > 1000, "chest layer found");
        for (size_t i = 0; i < chests->count; ++i)
        {
            for (size_t j = i + 1; j < chests->count; ++j)
            {
                const double dx = chests->points[i].x - chests->points[j].x;
                const double dy = chests->points[i].y - chests->points[j].y;
                check(dx * dx + dy * dy > 600.0 * 600.0, "two chest spots within 6 m of each other");
            }
        }
    }
    std::printf("spots: all passed\n");
    return 0;
}
