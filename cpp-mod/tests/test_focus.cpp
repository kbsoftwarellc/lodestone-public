// Native unit test for focus mode (no engine).
#include "../mods/CairnMap/src/cairn_data.hpp"
#include "../mods/CairnMap/src/cairn_focus.hpp"
#include "../mods/CairnMap/src/cairn_offscreen.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sstream>

using namespace CairnMap;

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
    // Every tip belongs to a real effigy, or it would never show.
    for (const auto& t : Focus::kTips)
    {
        bool found = false;
        for (const auto& e : Data::kEffigies)
        {
            found = found || (e.x == t.x && e.y == t.y);
        }
        check(found, "tip is on an effigy");
    }
    check(Focus::tip_for(40790, 388870) != nullptr, "desert effigy has a tip");
    check(Focus::tip_for(0, 0) == nullptr, "no tip elsewhere");

    // Way in: go there first, then the target. Being close to the target does not count.
    check(!Focus::passed_way_in(false, 9000, 2200), "22 m from the target through rock: not there yet");
    check(Focus::passed_way_in(false, 1400, 9000), "reached the way in");
    check(Focus::passed_way_in(true, 9000, 2200), "stays passed on the way to the target");
    check(Focus::passed_way_in(true, 20000, 9000), "still near the target: stays passed");
    check(!Focus::passed_way_in(true, 20000, 20000), "left both: start over");

    // Saving: one per target, again in the same spot removes it, elsewhere moves it.
    {
        std::vector<Focus::WayIn> all;
        check(Focus::save_way_in(all, {100, 200, 1000, 2000, 50}), "saved");
        check(Focus::save_way_in(all, {100, 200, 5000, 2000, 50}) && all.size() == 1 && all[0].x == 5000, "moved");
        check(Focus::save_way_in(all, {900, 200, 5000, 2000, 50}) && all.size() == 2, "second target");
        check(!Focus::save_way_in(all, {100, 200, 5100, 2000, 50}) && all.size() == 1, "removed");
        check(Focus::find_way_in(all, 900, 200) && !Focus::find_way_in(all, 100, 200), "the right one is left");
    }

    // The file survives a round trip, and junk in it is skipped.
    {
        std::vector<Focus::WayIn> all{{40790, 388870, 41000, 380000, 1234}, {-5, -6, -7, -8, -9}};
        std::wstringstream f;
        Focus::write_ways_in(f, all);
        const auto back = Focus::read_ways_in(f);
        check(back.size() == 2 && back[0].tx == 40790 && back[0].z == 1234 && back[1].y == -8, "round trip");
        std::wstringstream junk(L"hello\n1 2 3\n\n1 2 3 4 nan\n1 2 3 4 1e30\r\n10 20 30 40 50\r\n10 20 1 1 1\n");
        const auto ok = Focus::read_ways_in(junk);
        check(ok.size() == 1 && ok[0].x == 30 && ok[0].z == 50, "junk and duplicates skipped");
    }

    // Directions agree with the arrows on the ring: Unreal yaw turns from +X toward +Y.
    check(std::wstring(Focus::turn_text(OffScreen::turn(100, 0, 0))) == L"straight ahead", "ahead");
    check(std::wstring(Focus::turn_text(OffScreen::turn(0, 100, 0))) == L"to your right", "right");
    check(std::wstring(Focus::turn_text(OffScreen::turn(0, -100, 0))) == L"to your left", "left");
    check(std::wstring(Focus::turn_text(OffScreen::turn(-100, 1, 0))) == L"behind you", "behind");
    check(std::wstring(Focus::turn_text(350)) == L"straight ahead", "350 degrees is nearly ahead");
    check(std::wstring(Focus::turn_text(-30)) == L"slightly left", "slightly left");

    check(Focus::guide_text(3000, 4000, true, true, 90) == L"50 m, to your right, 40 m up", "distance is 3-D");
    check(Focus::guide_text(3000, -4000, true, false, 0) == L"50 m, 40 m down", "no heading, no turn");
    check(Focus::guide_text(3000, 4000, false, true, 0) == L"30 m, straight ahead", "unknown height is left out");
    check(Focus::guide_text(100, -5000, true, true, 170) == L"50 m, 50 m down", "right above it: no turn");

    // Picking: the one pointed at, never one past its own limit; a tie goes to the nearer.
    check(Focus::pick({}) == -1, "nothing to pick");
    check(Focus::pick({{50, 40, 1}, {90, 40, 1}}) == -1, "nothing pointed at");
    check(Focus::pick({{30, 40, 1}, {10, 40, 900}, {5, 4, 1}}) == 1, "closest within its limit");
    check(Focus::pick({{10, 40, 900}, {10, 40, 100}}) == 1, "tie: the nearer one");
    check(Focus::pick({{std::nan(""), 40, 1}, {20, 40, 1}}) == 1, "a point on the other map (NaN) is skipped");

    std::printf("focus: all passed\n");
    return 0;
}
