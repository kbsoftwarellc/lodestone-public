# Lodestone changelog

Every build handed to anyone gets a version. It shows in the map panel title
("Lodestone 0.3.0") and in `UE4SS.log` (`[Lodestone] v0.3.0 loaded`). Bump
`LODESTONE_VERSION` in `dllmain.cpp`, `mod/Info.json` and this file together.

## 0.6.1 — 2026-11-29 (commit ec1e5ad, DLL sha256 e46677dc…)
- A treasure chest's icon goes away once the chest is looted and removed, and comes
  back when a chest is seen there again: in the world, on the compass, the minimap
  and the map. An opened chest that is still there keeps its icon. Focus on a chest
  ends when its icon goes.
- It only goes when you are close (40 m, or up to 100 m when chests show from twice
  that far) and a new scan agrees. A respawned chest is noticed once it loads near
  you, not from across the map.
- A spot where no chest was seen this session (say, looted before a restart) is hidden
  after about 3 s within 40 m, but only once another chest has shown from 80 m or
  more. Nothing is saved: after a restart every icon is back until then.
- Hidden chests are kept through a death or a fast travel, not into another world.

## 0.6.0 — 2026-11-29 (commit b916a9d, DLL sha256 e26e665f…)
- Hunting grounds (new layer, on by default): up to 8 places on the map where the
  most species you have caught fewer than `CatchBelow` (5) of can spawn. Each shows
  its rank, what to catch there and your counts ("Snock 2/5"); "(night)" = only at
  night. #1 adds the most species, #2 the most of the rest, and so on.
- A species counts at a stop when checking every normal spawn spot within 300 m once
  should turn up at least 0.5 of it on average. Not a promise. Bosses and dungeons
  are left out; group size and weather are not considered.
- Focus on a stop with F3: the text lists what to catch, and near the stop "Pals:
  under 5 caught" still shows. It ends when nothing you need is likely there.
- With PalBreed installed, species it says you can breed right now go last and say
  "(can breed)". Its plan is read again at each map open.
- The stops are planned again when the species you need change, checked every 5 s
  after the first map open. Their icons move the next time the map is opened.

## 0.5.0 — 2026-11-29 (commit b7f8cbb, DLL sha256 4ccd82ab…)
- Focus mode (F3 replaces the old waypoint). In game, look at a marker and press F3
  (nothing near the middle of the screen: the nearest one). On the map, point at any
  icon and press F3. Press F3 again to stop.
- While focused, the compass, minimap and in-world markers show only that target,
  plus a real tracked Pal, which still comes first. The map keeps all its icons and
  rings the target.
- Text under the compass: name, distance, which way to turn, how far up or down.
  Needs `WorldMarker=1`, like the in-world markers.
- Way in: stand at the entrance to a focused target and press F4. From then on the
  focus leads there first, then (within 15 m of it) to the target. F4 in the same
  spot removes it. Saved in `ways_in.txt` next to `settings.txt`, which can be shared.
  These are straight-line directions, not a route around obstacles.
- Tips for two hard effigies (Exp Bonus, desert and snow).
- Ends by itself when an effigy or note is collected, a Pal is caught or defeated, or
  a Pal or egg is gone or not seen for 3 minutes. A target that stays put is kept
  after a restart.

## 0.4.5 — 2026-11-29 (commit ad5bcff, DLL sha256 778759e7…)
- The effigy type list no longer offers Move Speed (Mimog Effigy): none are placed
  in the world. Guides say you get one for catching 5 of a species. Any type with
  none in the data is hidden, and a saved filter for one loads as All types.

## 0.4.4 — 2026-11-29 (commit 53477b1, DLL sha256 d0f84b75…)
- Fixed two effigy markers that led nowhere. The Exp Bonus effigy drawn inside a
  snow mountain at map (-344, 270) is really at (-145, 618), 512 m up. The Capture
  Power marker at (170, 16) was for an effigy no longer in the game; the one the
  game has now, at (210, 19), is added. Every effigy marker now matches the game
  files (407 of 407, by ID and position).
- Fixed 576 ore and berry points drawn in the wrong place: Ore 224, Coal 194, Pure
  Quartz 70, Sulfur 55, Red Berries 33. Their game data is an offset from a
  placement box and was used as a map position; 455 of them sat on the map's
  center. A few heights may be off.
- Extraction tools read the real position field and apply parent transforms.

## 0.4.3 — 2026-11-29 (commit 692690b, DLL sha256 93d4b2ab…)
- In-world markers that are out of view (behind you, off to a side, above or below)
  no longer disappear: they move to a ring around the middle of the screen, with an
  arrow toward them and the distance. Right = turn right, bottom = behind you.
- The nearest `WorldArrowMax` (8, up to 16, 0 = off) get one, the tracked Pal always
  first. Icons in the same direction spread out; each arrow still points the real way.
- A real tracked Pal stands out from a spot where one might spawn. Real: bigger icon,
  pulsing red glow, red text (bigger, pulsing, red distance on the compass). Last
  seen: steady orange. Possible spawn: smaller and faded.

## 0.4.2 — 2026-11-29 (commit 7b4013d, DLL sha256 2e79360a…)
- Track a Pal: a spawn point is ruled out as soon as another Pal from its list is
  seen there, before you reach it (a point spawns one group at a time). It stays
  hidden while that Pal is there and for 10 minutes after. The Pal must be wild,
  within 30 m of the point, and clearly nearest to it; Pals that can come with the
  tracked one do not count. A real tracked Pal still always wins.
- Hidden points no longer stay hidden when you switch to another Pal.

## 0.4.1 — 2026-11-29 (commit 4d44950, not handed out: part of 0.4.2)
- Items inside dungeons no longer show as pins on the map, or on the compass and
  minimap while you are on the surface: all Life Lotus (700) and Dog Coins (128),
  and the underground part of Paldium (887 of 2060), Ore Rocks (368), Mushrooms
  (79) and Skill Fruit (4). Those pins pointed at empty ground. The data does not
  say which entrance leads to which room, so they cannot be moved to the entrance.
- Inside a dungeon the compass and minimap show the ones in there with you, like
  the in-world icons.
- Life Lotus and Dog Coin are marked "(dungeon)" in the panel; the other counts are
  what the map can show.

## 0.4.0 — 2026-11-29 (commit 17219c8, DLL sha256 b1288a34…)
- In-world markers for every item on a layer that is on, as you get close: ore,
  chests, eggs, notes, dungeons, towers and the rest. Height included, so the icon
  sits on the item. Effigies and notes show within `WorldMarkerRange` (300 m),
  everything else within `WorldItemRange` (150 m, 0 = off).
- At most `WorldItemMax` icons at once (20, up to 30), nearest first and 5 per
  layer. The nearest of each layer also shows its name and distance.
- Distance counts height, so dungeon items (Life Lotus, Dog Coins) show only when
  you are in there with them. Enemy Camps and most Kinship Peaches have no known
  height: their icon is level with you (right direction, no up/down).
- Effigy and note markers no longer need the map opened first, and never show one
  you have already collected. Fast travel, towers and sealed realms still need the
  map opened once.
- A marker on a live thing (egg, dungeon, schematic, Pal) goes away as soon as the
  game removes it. Ore, chests and other fixed spots stay: the mod cannot tell
  whether one has been emptied.
- Collected notes: names are compared without upper/lower case, and the check now
  notices any change to the list, not just its length. A possible fix for notes
  that stayed on the compass after being collected.

## 0.3.3 — 2026-11-29 (commit 67ead89, DLL sha256 c2f9323f…)
- Track a Pal: a real one always beats a possible spawn spot, however far away it
  is. The target is the nearest one in view, else one seen in the last 3 minutes
  (the marker says "last seen"), else a spawn spot.
- One that drops out of view (you flew past) is remembered. It is forgotten when it
  is caught or dead, or when you are within 50 m of where it was (height counts)
  and it is not there.
- The in-world marker shows a real one past `WorldMarkerRange`, the compass never
  drops it for nearer markers, the minimap shows it instead of the spawn spots, and
  the big map adds it as a bigger icon.

## 0.3.2 — 2026-11-29 (commit 75532d4, DLL sha256 a5baa20e…)
- Track a Pal: a spawn spot is checked about 2 seconds after you arrive, not up to
  8. Layers that are off no longer take a turn in the live scan, the Pal scan runs
  every second while a Pal is tracked, and a spot is checked as soon as you have
  been there 1.5 s (time for its Pals to load in).
- The other live layers (eggs, dungeons, schematics, lucky, catch) also update
  sooner when some of them are off.

## 0.3.1 — 2026-11-27 (commit f10a6ac, DLL sha256 6362b66f…)
- Fix: opening the map inside the World Tree drew nothing until the main map had
  been opened that session (0.3.0). The main-map fit is now saved in
  `calibration.txt` and loaded at start, so the World Tree map works right away
  (on a first-ever run, switch to the main map once).

## 0.3.0 — 2026-11-27 (commit c26b5f5, DLL sha256 d624b0ac…)
- Track a Pal, live: when a wild one of the tracked species is near, the compass
  points at the real Pal. A marked spawn spot you reach (50 m) with none there is
  hidden for 10 minutes and the next nearest takes over.
- In-world marker: an icon on screen right over the tracked Pal (or its spawn spot)
  and the nearest effigy, height included, with name, distance and "up/down".
  `WorldMarker=0` turns it off; `WorldMarkerRange` (metres, default 300).
- Effigy heights read from the game pak (406 of 407).
- Version number in the panel title and the log.

## 0.2.0 — 2026-11-27 (commit 1733599, DLL sha256 33e682fa…)
Shared as `Lodestone-latest-2026-11-27.zip` before versions were shown in game.
- World Tree: its points draw on the World Tree map, not off the main map's
  top-left edge.
- Track a Pal: marks the spawn areas where it is likeliest (was 0 points for Mimog).
- Pal picker shows real names (Mimog, not MimicDog).
- Boss dungeons, cave sites, treasure spots, map towers and NPC layers; readable
  compass icons; perf and stability work since 0.1.0.

## 0.1.0
First release.
