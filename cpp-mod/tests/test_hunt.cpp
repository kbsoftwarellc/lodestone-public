// Native unit test for the hunting-ground planner (no engine).
#include "../mods/CairnMap/src/cairn_hunt.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

using namespace CairnMap;
using Hunt::Want;

static void check(bool ok, const char* what)
{
    if (!ok)
    {
        std::printf("FAIL: %s\n", what);
        std::exit(1);
    }
}

// Optional: test_hunt DATA = time the planner on real spawn data.
static int bench(const char* path)
{
    std::ifstream f(path);
    size_t ns = 0, na = 0, np = 0;
    f >> ns >> na >> np;
    Hunt::World w;
    w.species = ns;
    std::vector<Want> want(ns, Want::No);
    for (auto& v : want)
    {
        int n = 0;
        f >> n;
        v = n ? Want::First : Want::No;
    }
    w.areas.resize(na);
    for (auto& a : w.areas)
    {
        size_t n = 0;
        f >> n;
        a.resize(n);
        for (auto& s : a)
        {
            f >> s.species >> s.any >> s.by_day;
        }
    }
    w.points.resize(np);
    for (auto& p : w.points)
    {
        f >> p.x >> p.y >> p.z >> p.area;
    }
    check(static_cast<bool>(f), "bench data read");
    for (size_t max : {Hunt::kMaxStops, size_t{60}})
    {
        const auto t0 = std::chrono::steady_clock::now();
        const auto stops = Hunt::plan(w, want, max);
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0);
        std::unordered_set<int> got;
        for (const auto& s : stops)
        {
            for (const auto& x : s.found)
            {
                got.insert(x.species);
            }
        }
        std::printf("up to %zu: %zu stops, %zu species, %lld us\n", max, stops.size(), got.size(),
                    static_cast<long long>(us.count()));
        for (size_t i = 0; i < stops.size() && i < 8; ++i)
        {
            std::printf("   map (%.0f, %.0f): %zu species\n", (stops[i].y - 158000) / 459,
                        (stops[i].x + 123888) / 459, stops[i].found.size());
        }
    }
    return 0;
}

int main(int argc, char** argv)
{
    if (argc > 1)
    {
        return bench(argv[1]);
    }
    // Areas: 0 = species 0 and 1; 1 = species 2; 2 = species 3 (10%); 3 = species 4 at night.
    Hunt::World w;
    w.species = 5;
    w.areas = {{{0, 0.5, 0.5}, {1, 0.5, 0.5}}, {{2, 1.0, 1.0}}, {{3, 0.1, 0.1}}, {{4, 0.6, 0.0}}};
    w.points = {{0, 0, 10, 0},       {20000, 0, 10, 0},  {1000000, 0, 10, 1}, {1000000, 8000, 10, 1},
                {-1000000, 0, 10, 2}, {0, 1000000, 10, 3}};
    const std::vector<Want> all(5, Want::First);

    {
        const auto stops = Hunt::plan(w, all);
        check(stops.size() == 3, "three places, the 10% one is too rare");
        check(stops[0].found.size() == 2 && stops[0].found[0].expected == 1.0, "most species first");
        check(stops[1].found[0].species == 2, "then the one to expect more of");
        check(stops[2].found[0].species == 4 && stops[2].found[0].night, "night only is marked");
        check(!stops[0].found[0].night, "a daytime one is not");
        check(Hunt::plan(w, all, 1).size() == 1, "never more than asked for");
    }
    {
        std::vector<Want> want(5, Want::No);
        check(Hunt::plan(w, want).empty(), "nothing needed, no stops");
        want[2] = Want::First;
        const auto stops = Hunt::plan(w, want);
        check(stops.size() == 1 && stops[0].found.size() == 1, "only what is needed");
        check(stops[0].found[0].expected == 2.0, "both spots count");
    }
    {
        // One that has to be caught beats two that can be bred.
        std::vector<Want> want{Want::Last, Want::Last, Want::First, Want::No, Want::No};
        const auto stops = Hunt::plan(w, want);
        check(stops.size() == 2 && stops[0].found[0].species == 2 && stops[1].found.size() == 2,
              "breedable ones go last");
        // In one place, the one to catch is listed first even if it is rarer.
        Hunt::World mix;
        mix.species = 2;
        mix.areas = {{{0, 3.0, 3.0}, {1, 0.6, 0.6}}};
        mix.points = {{5, 5, 5, 0}};
        const auto one = Hunt::plan(mix, {Want::Last, Want::First});
        check(one.size() == 1 && one[0].found[0].species == 1, "listed first too");
    }
    {
        // A circle is round, works across zero, and stops at 300 m.
        Hunt::World edge;
        edge.species = 1;
        edge.areas = {{{0, 0.3, 0.3}}};
        edge.points = {{-100, -100, 0, 0}, {29000, 0, 0, 0}, {29000, 29000, 0, 0}};
        const Hunt::Grid grid(edge, {Want::First});
        check(grid.at(0, 0).size() == 1 && std::abs(grid.at(0, 0)[0].expected - 0.6) < 1e-9, "circle edge");
        check(grid.at(500000, 0).empty(), "nothing far away");
    }
    {
        // Bad indices in the data must not be followed.
        Hunt::World bad;
        bad.species = 1;
        bad.areas = {{{7, 1.0, 1.0}, {-1, 1.0, 1.0}}};
        bad.points = {{0, 0, 0, 0}, {0, 0, 0, 9}, {0, 0, 0, -1}};
        check(Hunt::plan(bad, {Want::First}).empty(), "unknown species and areas are skipped");
        check(Hunt::plan({}, {}).empty(), "no data");
    }
    {
        std::stringstream f("PalBreed 0.3.1\r\n2 species under 5 captures: A + B\r\n\r\n"
                            "#065 Felbat  0/5  (need 5 more)\r\n    Loomen M (party) + Robinquill F (party)\r\n"
                            "    ... 16 more\r\n\r\n"
                            "#111B Kitsun Noct  3/5  (need 2 more)\r\n"
                            "    Univolt M (box) + Lyleen F (box) -> Nyafia, then Nyafia + Kitsun M (box)\r\n"
                            "    X M (box) + Y F (box)\r\n\r\n"
                            "#023B Tanzee Ignis  2/5  (need 3 more)   [count adds a + b]\r\n"
                            "    no route from the pals you hold - catch it\r\n"
                            "    parent pairs (any you could get): Flambelle + Tanzee\r\n\r\n"
                            "#204 Astralym  0/5  (need 5 more)\r\n"
                            "    parent pairs (any you could get): A + B\r\n#\r\n#1\r\n    A + B\r\n");
        const auto got = Hunt::breedable(f);
        check(got.size() == 1 && got.contains(L"Felbat"), "only a direct pair counts");
        std::stringstream empty;
        check(Hunt::breedable(empty).empty(), "no file, nothing breedable");
    }
    std::printf("hunt: all passed\n");
    return 0;
}
