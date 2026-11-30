// CairnMap — map collectables for Palworld 1.0+ (see docs/SPEC-2.0.md)
// P1: static layers rendered as tinted dots in our own canvas, positioned by
// the boss-tower-anchored projection (cairn_project.hpp, unit-tested natively).
// ABI target: UE4SS v3.0.1 (Okaetsu experimental-palworld, c2ac246, MSVC).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <fstream>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

// NOMINMAX: Windows.h defines min/max as macros, which breaks std::max inside
// UE4SS's UnrealString.hpp. WIN32_LEAN_AND_MEAN drops winsock/ole/rpc headers we
// have no use for. Windows.h is here solely for GetModuleFileNameW, to locate the
// mod's own directory for settings.txt.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <DynamicOutput/Output.hpp>
#include <Input/Handler.hpp>
#include <Input/KeyDef.hpp>
#include <Mod/CppUserModBase.hpp>
#include <UE4SSRuntime.hpp>
#include <Unreal/Core/Containers/FString.hpp>
#include <Unreal/FAssetData.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UAssetRegistry.hpp>
#include <Unreal/UAssetRegistryHelpers.hpp>
#include <Unreal/Hooks/Hooks.hpp>
#include <Unreal/UClass.hpp>
#include <Unreal/UObjectArray.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UFunction.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/UScriptStruct.hpp>
#include <Unreal/UStruct.hpp>
#include <Unreal/Engine/UDataTable.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>

#include "cairn_data.hpp"
#include "cairn_relic_types.hpp"
#include "cairn_relic_z.hpp"
#include "cairn_point_z.hpp"
#include "cairn_world_items.hpp"
#include "cairn_spawn_tell.hpp"
#include "cairn_offscreen.hpp"
#include "cairn_focus.hpp"
#include "cairn_hunt.hpp"
#include "cairn_spots.hpp"

// The release number. Bump with mod/Info.json and CHANGELOG.md on every build that is
// handed to anyone: it shows in the map panel title and the load line of UE4SS.log, so a
// player can tell which build they run.
#define LODESTONE_VERSION L"0.6.1"
#include "cairn_project.hpp"

namespace CairnMap
{
    using namespace RC;
    using namespace RC::Unreal;

    // Dot sizing tunables, overridable from settings.txt so they can be dialled in
    // without a CI round-trip. See Mod::dot_render_scale for what they mean.
    inline double g_dot_scale = 1.0;   // user multiplier on the base sizes below
    inline double g_dot_growth = 0.0;  // px = base * zoom^growth; 0 = same size at every zoom

    // Dev only: save directory to auto-load from the title screen (Mod::try_autoload).
    // Empty = off, and it stays empty unless settings.txt names a world -- a mod that
    // loads a save on its own is a bug to everyone except us.
    inline std::wstring g_autoload_world;

    // Debug=1 in settings.txt turns the periodic diagnostics back on: the compass /
    // minimap / live-scan status lines, the per-map-open player probe, the overlay
    // leak counter and the F4 spawner census. Off by default -- together they were
    // over half of UE4SS.log in a normal session, and some cost a full object-array
    // walk just to print a number. One-per-event lines (built, placed, calibrated)
    // and every warning stay on regardless.
    inline bool g_debug = false;

    // Catch layer: point at the nearest wild Pal of a species caught fewer than this many
    // times (CatchBelow). 5 by request; the Paldeck's own bonus tiers are the usual reason
    // to want a number here.
    inline int g_catch_below = 5;

    // In-world marker (WorldMarker): an icon drawn ON SCREEN over the exact spot of the
    // tracked Pal (live one, else its nearest unchecked spawn point) and the nearest
    // effigy, once within WorldMarkerRange metres. Kenny 11-27: "an icon in my game
    // pointing me exactly to the location".
    inline bool g_world_marker = true;
    inline double g_world_marker_range = 300.0;

    // The same, for every item of every layer that is on (Kenny 11-29: "show all items in
    // game as you get close"): within WorldItemRange metres (0 = off), at most
    // WorldItemMax icons. Effigies and notes use WorldMarkerRange.
    inline double g_world_item_range = 150.0;
    inline int g_world_item_max = 20;

    // Markers that are out of view move to a ring around the middle of the screen with an
    // arrow toward them (Kenny 11-29: "just arrow pointing behind me"): the nearest this
    // many, the tracked Pal always among them. 0 = none.
    inline int g_world_arrow_max = 8;

    // How many EV stops brighter the minimap terrain is rendered at night
    // (MinimapTerrainNightBoost). The terrain is a LIT capture, so it is exactly as dark
    // as the night it photographs; one exposure value could not suit both night and noon.
    inline double g_terrain_night_boost = 2.5;

    // Records the longest run of a scope into `slot` (a long long, or an atomic one
    // when the scope runs off the game thread). Feeds the 5-minute cost summary.
    template <typename Slot>
    struct PerfMax
    {
        Slot& slot;
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~PerfMax()
        {
            const long long us =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                    .count();
            if (us > slot)
            {
                slot = us;
            }
        }
    };

// Native minimap (#26), replacing the ore compass: an always-on HUD widget we
// build ourselves, so there is no game widget to fight for icon placement (the
// compass's fatal problem). This is the SPIKE gate -- it draws only the frame
// (a square, top-right, on WBP_PlayerUI's CanvasPanel_Root) so the one real
// unknown, "can we put a persistent widget on the gameplay HUD", is proven
// before the coordinate transform and dots go in. Off by default until then.
inline bool g_minimap = false;
// Minimap placement on a 3x3 grid so it can dodge any HUD element. ax/ay each
// take 0 (left/top), 0.5 (center) or 1 (right/bottom); settings.txt names them
// with a two-letter code, vertical then horizontal (TL TC TR CL CC CR BL BC BR).
// Margins push it in from an edge and are ignored on a centered axis. Default
// CL (center-left), clear of the top-right quest tracker.
inline double g_minimap_ax = 0.0;   // horizontal: 0 left, 0.5 centre, 1 right
inline double g_minimap_ay = 0.5;   // vertical:   0 top,  0.5 centre, 1 bottom
inline double g_minimap_ox = 14.0;
inline double g_minimap_oy = 14.0;
inline double g_minimap_px = 220.0;      // square edge in screen px (MinimapSize)
inline double g_minimap_range_uu = 6000.0;   // half-width shown, world units (MinimapRange m * 100); 60 m
// Speed-based auto-zoom (PalMiniMap's "autozoom while moving"): widen the minimap
// as you travel so more of the way ahead is on screen, then ease back in at rest.
// A MULTIPLIER on the F9/F10 base range -- it never writes g_minimap_range_uu, so
// the user's chosen zoom is preserved. Off => always the base range.
inline bool g_minimap_autozoom = true;
inline double g_minimap_autozoom_max = 2.5;   // range multiplier at full travel speed
// EXPERIMENTAL terrain (MinimapTerrain): spawns a top-down SceneCapture2D whose
// render target is the minimap background -- live world geometry, like PalMiniMap.
// Opt-in: it spawns an actor and renders the scene a second time each frame (GPU
// cost), and a wrong ProcessEvent layout on the spawn path could crash. Off until
// proven.
inline bool g_minimap_terrain = false;
// Terrain capture tuning -- sweepable via settings.txt while diagnosing the
// flat-yellow render, so combos can be tried without a rebuild. Height above the
// player (uu) trades atmospheric-fog washout (high) against clipping local relief
// (low). Source is the ESceneCaptureSource: 2 = FinalColorLDR (tonemapped, includes
// fog), 0 = SceneColorHDR, 7 = BaseColor (unlit albedo -- no fog/lighting, the
// leading fix for the yellow haze).
// Schematic puzzle towers: hide the ones this player has already solved (1 = on, the
// point of the layer -- show what is still out there). 0 shows every nearby tower.
// Solved state comes from the player record's ItemPickupObtainForInstanceFlag.
inline bool g_schematic_hide_found = true;
inline double g_terrain_height = 12000.0;   // 120 m
// SCS_FinalColorLDR. BaseColor(7) was tried for a time-independent "static" map and it
// LOOKED right in daylight, but it renders only albedo: every emissive/UI-ish material
// (the world's POI sprites) has no BaseColor, so they came out as flat BLACK and WHITE
// BOXES -- Kenny's "black boxes". Lit FinalColorLDR draws them as their real coloured
// art, exactly like PalMiniMap, and keeps water/ocean + structures reading correctly.
// Day/night variance is handled by the exposure dial below, not by giving up lighting.
inline int g_terrain_source = 2;            // SCS_FinalColorLDR
// Lit source (FinalColorLDR=2) keeps emissive POI icons coloured (BaseColor=7 shows
// albedo only -> those icons go black), but the bright top-down view can blow out.
// Auto-exposure ADAPT was tried (let night brighten, day darken) but never fired: a
// scene capture's eye adaptation needs the EyeAdaptation showflag, OFF by default on
// captures, so it stayed dark. So the capture is forced to MANUAL exposure and this is
// a direct brightness dial in EV stops: 0 = neutral, positive = brighter, negative =
// darker. Tune one value so both day and night read (night black -> raise it).
inline double g_terrain_exposure = 1.0;
// Display-side brightness GAIN for the terrain render target. BaseColor (source 7)
// is raw unlit albedo -- no capture-side exposure/tonemap applies to it, and it is
// time-INDEPENDENT (identical day and night, which is the point of a static map).
// The RT shows through a Slate MATERIAL brush (M_CapturedMaterial), and Slate
// multiplies the material's output by the image's ColorAndOpacity tint, so this is
// a uniform multiply: <1 dims (tame a blown-out midday), >1 brightens (lift a too-
// dark albedo -- Kenny: "a little too dark during day"). One value covers day AND
// night since BaseColor never changes with the sun. Sweepable live via settings.txt.
inline double g_terrain_brightness = 1.3;
// Rotate the map with the player (player-forward = up, "you" arrow fixed pointing
// up) vs north-up (map fixed, arrow rotates to your facing). Default ROTATE: once
// the rotation sign was fixed (90 + yaw -- the game's yaw is clockwise), Kenny asked
// for the arrow pinned up and the map spinning under it. F6 toggles to north-up.
inline bool g_minimap_rotate = true;

// Compass strip (#24 revival). A thin horizontal HUD bar that shows the nearest
// uncollected node of every enabled layer at its CAMERA-RELATIVE bearing --
// centre = straight ahead, left/right = to your sides -- with vanilla's own item
// art and a distance readout. Unlike the native ore compass (which builds our
// icons but never aims them -- render(0,0), a proven dead end), we draw the strip
// ourselves so placement is entirely ours. Default ON: this is the nav tool now.
inline bool g_compass = true;
inline double g_compass_w = 720.0;    // strip width in screen px (CompassWidth)
inline double g_compass_h = 44.0;     // strip height in screen px (CompassHeight)
inline double g_compass_arc = 90.0;   // half-arc in degrees shown each side of centre (CompassArc)
// Off-arc markers (CompassEdges). A layer whose nearest node fell outside the arc used to
// vanish from the strip. With this on it parks just past the strip's end on the side you
// would turn toward (« left / right »), or -- within CompassBehindArc degrees of straight
// back -- in a "behind" row under the strip. Default on (Kenny asked for it).
inline bool g_compass_edges = true;
inline double g_compass_behind_arc = 30.0;   // half-cone around straight back (CompassBehindArc)
// Degrees added to the camera forward bearing before placing markers (CompassYawOffset).
// The whole strip rotates by this: 180 flips front<->back, ±90 rotates a quarter. Default 0
// = markers centre on what you face. Exposed so a wrong reference is a settings edit, not a
// rebuild -- this constant has flip-flopped once and can't be verified without mouse-look.
inline double g_compass_yaw_offset = 180.0;   // default 180: with CompassFlipEast on, a north
                                              // marker showed south (clean 180) -- see below
// Reflect the WORLD east axis before bearing markers (CompassFlipEast). A rotation
// (yaw offset) can't fix a left/right MIRROR -- turn-response stays correct (turn right
// -> markers slide left) yet a marker that is actually NE shows at NW (Kenny). That is
// the world bearing frame being reflected relative to the yaw frame; flipping the east
// delta corrects it while leaving the turn response intact. Default ON (Kenny's un-
// flipped build mirrored). With this + CompassYawOffset, any orientation is reachable
// from settings.txt -- no rebuild to chase the sign (mouse-look can't be scripted).
inline bool g_compass_flip_east = true;
// Fire the lucky-Pal range alert (LuckySound). Interim = a log line; a real in-engine cue
// comes in a follow-up (an OS beep is a USER32 import that breaks the DLL's import allowlist
// and is unreliable through Proton). Default on.
inline bool g_lucky_sound = true;
// How often each live actor layer (eggs / dungeons / lucky) refreshes on the compass WITHOUT
// opening the map, in seconds (CompassLiveSec). The layers that are ON rotate one-per-fire, a
// fire every g_compass_live_sec/3 s. Lower = snappier, higher = less CPU. Default 6. The Pal
// scan runs on its own faster clock while a Pal is tracked (kTrackWalk).
inline double g_compass_live_sec = 6.0;

// Track-one-Pal (species layer). The INTERNAL Pal name (e.g. SheepBall = Lamball),
// as it appears in DT_PalWildSpawner's Pal_N columns. When set and the "Pal" layer
// is on, the map marks every placement that spawns this species (join over
// DT_PalSpawnerPlacement x DT_PalWildSpawner). Default is a common starter so the
// feature is visible on first toggle; change via TrackPal in settings (an in-game
// picker comes next). Empty = track nothing.
inline std::wstring g_track_pal = L"SheepBall";
// Effigies-by-type filter (#43). Each effigy is a relic with an EPalRelicType
// (0..12; Data::kEffigyType[] parallels kEffigies). -1 = show all types (default);
// 0..12 = show only that type, and the compass points to the nearest of it. Set
// in-game via the EFFIGIES type picker, persisted as TrackRelic.
inline int g_track_relic = -1;
static_assert(std::size(Data::kEffigyType) == std::size(Data::kEffigies),
              "kEffigyType must stay parallel to kEffigies -- regenerate cairn_relic_types.hpp");
static_assert(std::size(Data::kEffigyZ) == std::size(Data::kEffigies),
              "kEffigyZ must stay parallel to kEffigies -- regenerate cairn_relic_z.hpp");
// Placement: same two-letter anchor grid as the minimap, default TC (top-centre,
// under vanilla's own compass bar). Margins push in from an edge.
inline double g_compass_ax = 0.5;   // horizontal: 0 left, 0.5 centre, 1 right
inline double g_compass_ay = 0.0;   // vertical:   0 top,  0.5 centre, 1 bottom
inline double g_compass_ox = 0.0;
inline double g_compass_oy = 64.0;
// Config-popup launcher: a cog button on the open map (top-right), and the F5 hotkey.
// The button replaces the old "Configure map" text button. X/Y push in from the
// top-right corner so Kenny can nudge it to a spot that feels natural.
inline double g_menu_btn_size = 40.0;
inline double g_menu_btn_x = 0.0;
inline double g_menu_btn_y = 0.0;

// The focused target (F3, see FocusTarget), saved so it survives a relaunch. Only one
// that stays put: a Pal will not be there tomorrow. Z 1e9 = height not known.
inline double g_wp_x = 0.0;
inline double g_wp_y = 0.0;
inline double g_wp_z = 1.0e9;
inline double g_wp_layer = 1009.0;   // its layer id (1009 = a bare point, kWaypointLayer)
inline bool g_wp_on = false;

    // On-screen marker sizes, before DotScale. Sized for icons, not for the plain
    // coloured dots these started as -- an item icon has to be recognised, not
    // merely seen, and vanilla's own map markers are ~40px for comparison.
    //
    // DotGrowth stays 0 on purpose: a marker's job is to pin an exact spot, and a
    // marker that grows with zoom smothers the very thing it points at by the time
    // you are zoomed in far enough to care. Constant on-screen size is the feature.
    // Users who want bigger set DotScale (1.33 ~ double the original 14px).
    inline constexpr double kLayerDotPx = 21.0;    // ore/resource/POI layers
    inline constexpr double kEggDotPx = 27.0;      // live eggs, deliberately louder
    inline constexpr double kCollectDotPx = 30.0;  // effigies + notes, rarest of all
    // Live POI layers, which draw vanilla's compass glyphs rather than item art.
    // Those glyphs are drawn for a compass strip and carry a lot of transparent
    // margin, so the SAME box renders a visibly smaller mark than an item icon
    // does -- the size below is compensating for the art, not shouting louder.
    inline constexpr double kPoiDotPx = 32.0;

    // ------------------------------------------------------------ engine facade
    // ⚠ SPEC 2.6: everything here runs on the game thread (on_update).
    namespace Engine
    {
        // BlueprintCallable param blocks (natural MSVC layout, x64).
        struct ParamsGetChildrenCount
        {
            int32_t ReturnValue{};
        };
        struct ParamsGetChildAt
        {
            int32_t Index{};
            UObject* ReturnValue{};
        };
        struct ParamsIsVisible
        {
            bool ReturnValue{};
        };
        struct ParamsAddChildToCanvas
        {
            UObject* Content{};
            UObject* ReturnValue{};
        };
        // UPanelWidget::RemoveChild(UWidget*) -> bool. Detaches a stale overlay we
        // left on a reused map body before building a fresh one (ensure_layer_canvas).
        struct ParamsRemoveChild
        {
            UObject* Content{};
            bool ReturnValue{};
        };
        struct FVector2D_
        {
            double X{}, Y{};
        };
        struct ParamsSetPosition
        {
            FVector2D_ InPosition{};
        };
        struct ParamsSetSize
        {
            FVector2D_ InSize{};
        };
        struct ParamsSetAlignment
        {
            FVector2D_ InAlignment{};
        };
        struct ParamsSetAutoSize
        {
            bool bAutoSize{};
        };
        // UWidget::SetRenderScale(FVector2D) -- scales about RenderTransformPivot,
        // which defaults to the widget's centre, so it resizes without moving the dot.
        struct ParamsSetRenderScale
        {
            FVector2D_ Scale{};
        };
        struct FLinearColor_
        {
            float R{}, G{}, B{}, A{};
        };
        struct ParamsSetColorAndOpacity
        {
            FLinearColor_ InColorAndOpacity{};
        };
        // UTextBlock::SetColorAndOpacity takes an FSlateColor (SlateCore.hpp: 0x14 =
        // FLinearColor SpecifiedColor @0x00 + ESlateColorStylingMode ColorUseRule @0x10),
        // NOT a bare FLinearColor. Passing only the colour left ColorUseRule reading stack
        // garbage, flipping text white (UseColor_Specified=0) <-> black (Foreground=2).
        struct ParamsSetTextColor
        {
            FLinearColor_ SpecifiedColor{};
            uint8_t ColorUseRule{};   // 0 = UseColor_Specified
        };
        struct ParamsSetVisibility
        {
            uint8_t InVisibility{};
        };
        // UWidget::SetRenderOpacity(float). Multiplies over the brush tint, so it dims item
        // art without touching the colour the marker was styled with.
        struct ParamsSetRenderOpacity
        {
            float InOpacity{};
        };
        struct ParamsSetZOrder
        {
            int32_t InZOrder{};
        };
        struct ParamsSetOffsets
        {
            float Left{}, Top{}, Right{}, Bottom{};   // FMargin
        };
        struct ParamsSetAnchors
        {
            double MinX{}, MinY{}, MaxX{}, MaxY{};   // FAnchors
        };
        struct ParamsSetBrushFromTexture
        {
            UObject* Texture{};
            bool bMatchSize{};
        };
        // UImage::SetBrushResourceObject(UObject*) -- unlike SetBrushFromTexture (which
        // is typed UTexture2D* and no-ops on a render target), this takes any texture-
        // like object, so it is how a UTextureRenderTarget2D gets onto an Image.
        struct ParamsSetBrushResourceObject
        {
            UObject* ResourceObject{};
        };
        // Terrain minimap: a raw render target via SetBrushResourceObject renders flat
        // yellow on this build (the RT-display is broken, not the capture). PalMiniMap
        // and Palworld's own pal-preview UI both wrap the RT in a MATERIAL. We reuse the
        // vanilla M_CapturedMaterial (UI material with a texture parameter literally named
        // "RenderTarget") the same way.
        // UImage::SetBrushFromMaterial(UMaterialInterface*) -- point the brush at a material.
        struct ParamsSetBrushFromMaterial
        {
            UObject* Material{};
        };
        // UImage::GetDynamicMaterial() -> UMaterialInstanceDynamic*. Mints a MID from the
        // brush's current material, swaps the brush to it, and returns it -- the MID is
        // what SetTextureParameterValue mutates.
        struct ParamsGetDynamicMaterial
        {
            UObject* ReturnValue{};
        };
        // UMaterialInstanceDynamic::SetTextureParameterValue(FName ParameterName, UTexture*).
        // FName is 8 bytes in the frame (cf. ParamsOpenLevel::LevelName @0x08); Value @0x08.
        // Offsets are checked with verify_params before the call.
        struct ParamsSetTextureParameterValue
        {
            FName ParameterName{FName()};   // 0x00
            UObject* Value{};               // 0x08
        };
        struct ParamsSetIsChecked
        {
            bool InIsChecked{};
        };
        // A void, no-argument call. UFunction::ParmsSize is 0, so ProcessEvent
        // never reads this buffer; it exists only to satisfy call()'s template.
        struct ParamsNone
        {
        };

        struct ParamsIsUnlockMapPoint
        {
            bool ReturnValue{};
        };
        struct ParamsIsChecked
        {
            bool ReturnValue{};
        };
        // UPalIndividualCharacterParameter::IsRarePal (Pal.hpp:24738): no args, returns true
        // for the golden "lucky" wild-Pal variant.
        struct ParamsIsRarePal
        {
            bool ReturnValue{};
        };
        struct ParamsSetText
        {
            FText InText{};
        };
        // UWidget::SetClipping (UMG.hpp:1884). EWidgetClipping::ClipToBounds = 1
        // (SlateCore_enums.hpp:410). A TextBlock does NOT clip by default: it happily
        // draws past its slot and over whatever is next to it.
        struct ParamsSetClipping
        {
            uint8_t InClipping{};
        };
        // UTextLayoutWidget::SetJustification. ETextJustify::{Left=0,Center=1,Right=2}
        // (Slate_enums.hpp:136). Right-justifying the distance column keeps the
        // numbers on a common edge, so they read as a column instead of ragged text.
        struct ParamsSetJustification
        {
            uint8_t InJustification{};
        };
        struct FVector_
        {
            double X{}, Y{}, Z{};
        };
        struct ParamsGetActorLocation
        {
            FVector_ ReturnValue{};
        };
        // UPalLocationPoint::GetLocation() -- the POI equivalent of the above.
        struct ParamsGetLocation
        {
            FVector_ ReturnValue{};
        };
        struct ParamsGetPawn
        {
            UObject* ReturnValue{};
        };
        // UWidget::GetOwningPlayer() -> APlayerController* (UMG.hpp:1916). Owning
        // controller straight off a HUD widget -- no object-array walk, unlike
        // FindFirstOf. This is how the minimap gets the player without scanning.
        struct ParamsGetOwningPlayer
        {
            UObject* ReturnValue{};
        };
        struct FRotator_
        {
            double Pitch{}, Yaw{}, Roll{};   // CoreUObject.hpp:633, 3 doubles (LWC)
        };
        // AActor::K2_GetActorRotation() -> FRotator (Engine.hpp:7989).
        struct ParamsGetActorRotation
        {
            FRotator_ ReturnValue{};
        };
        // AActor::GetVelocity() -> FVector (cm/s == uu/s). Same shape as
        // K2_GetActorLocation (no args, FVector return). The movement component's
        // real velocity -- accurate and free of the position-delta noise (teleports,
        // dt gaps, frame stutter) that an inferred speed suffers.
        struct ParamsGetVelocity
        {
            FVector_ ReturnValue{};
        };
        // UWidget::SetRenderTransformAngle(float) -- rotates about the render pivot,
        // clockwise degrees in screen space (UMG.hpp:1870).
        struct ParamsSetRenderTransformAngle
        {
            float Angle{};
        };
        // FTransform (CoreUObject, Size 0x60). FQuat @0x00, Translation @0x20, then
        // 8 bytes of pad (FTransform is 16-aligned), Scale3D @0x40, 8 bytes tail pad.
        // The pads are real -- 10 contiguous doubles would be 0x50 and mis-place
        // CollisionHandlingOverride on the spawn call. alignas(16) so the compiler
        // also 16-aligns it inside a param frame: FinishSpawningActor's SpawnTransform
        // sits at 0x10 (after the Actor pointer + 8 pad), not 0x08.
        struct alignas(16) FTransform_
        {
            double QX{}, QY{}, QZ{}, QW{1.0};   // 0x00 identity quat
            double TX{}, TY{}, TZ{};            // 0x20 translation
            double pad0_{};                     // 0x38
            double SX{1.0}, SY{1.0}, SZ{1.0};   // 0x40 scale
            double pad1_{};                     // 0x58
        };
        static_assert(sizeof(FTransform_) == 0x60);
        static_assert(offsetof(FTransform_, TX) == 0x20);
        static_assert(offsetof(FTransform_, SX) == 0x40);
        // UKismetRenderingLibrary::CreateRenderTarget2D (Engine.hpp:14707).
        struct ParamsCreateRenderTarget2D
        {
            UObject* WorldContextObject{};   // 0x00
            int32_t Width{};                 // 0x08
            int32_t Height{};                // 0x0C
            uint8_t Format{};                // 0x10  ETextureRenderTargetFormat (RTF_RGBA8 = 2)
            FLinearColor_ ClearColor{};      // 0x14
            bool bAutoGenerateMipMaps{};     // 0x24
            UObject* ReturnValue{};          // 0x28
        };
        // UGameplayStatics::BeginDeferredActorSpawnFromClass (Engine.hpp:13443).
        struct ParamsBeginDeferredActorSpawn
        {
            UObject* WorldContextObject{};        // 0x00
            UObject* ActorClass{};                // 0x08 TSubclassOf
            FTransform_ SpawnTransform{};         // 0x10
            uint8_t CollisionHandlingOverride{};  // 0x70 (AlwaysSpawn = 1)
            UObject* Owner{};                     // 0x78
            UObject* ReturnValue{};               // 0x80
        };
        // UGameplayStatics::FinishSpawningActor (Engine.hpp:13421). SpawnTransform is
        // FTransform (16-aligned), so it sits at 0x10 after Actor + 8 bytes of pad.
        struct ParamsFinishSpawningActor
        {
            UObject* Actor{};              // 0x00
            FTransform_ SpawnTransform{};  // 0x10 (alignas(16) pads 0x08..0x10)
            UObject* ReturnValue{};        // 0x70
        };
        // AActor::K2_TeleportTo (Engine.hpp:7976) -- no sweep/hit-result out param.
        struct ParamsTeleportTo
        {
            FVector_ DestLocation{};    // 0x00
            FRotator_ DestRotation{};   // 0x18
            bool ReturnValue{};         // 0x30
        };
        // UPalGameInstance::SelectWorldSaveDirectoryName (Pal.hpp:22352) -- the same
        // call the title menu makes when you click a world.
        struct ParamsSelectWorldSaveDirectoryName
        {
            FString WorldSaveDirectoryName{};
            bool ReturnValue{};
        };
        // UGameplayStatics::OpenLevel (Engine.hpp:13364). Offsets are ASSUMED and
        // checked at runtime before calling -- same rule as SearchMapObjects, where
        // an assumed offset was wrong by 4 bytes.
        struct ParamsOpenLevel
        {
            UObject* WorldContextObject{};   // 0x00
            FName LevelName{FName()};        // 0x08
            bool bAbsolute{};                // 0x10
            uint8_t pad0_[7]{};              // 0x11
            FString Options{};               // 0x18
        };

        enum : uint8_t
        {
            Vis_Visible = 0,
            Vis_Collapsed = 1,
            Vis_Hidden = 2,
            Vis_HitTestInvisible = 3,
            Vis_SelfHitTestInvisible = 4,
        };

        // call() for a UFunction whose parameter layout has NOT been checked against this
        // build: refuses (false) when the engine's ParmsSize is larger than our struct, so a
        // wrong guess can never let ProcessEvent write past it.
        template <typename Params>
        auto call_sized(UObject* obj, const wchar_t* fn_name, Params& params) -> bool
        {
            if (!obj)
            {
                return false;
            }
            UFunction* fn = obj->GetFunctionByNameInChain(FName(fn_name, FNAME_Find));
            if (!fn || fn->GetParmsSize() > sizeof(Params))
            {
                return false;
            }
            obj->ProcessEvent(fn, &params);
            return true;
        }

        template <typename Params>
        auto call(UObject* obj, const wchar_t* fn_name, Params& params) -> bool
        {
            if (!obj)
            {
                return false;
            }
            UFunction* fn = obj->GetFunctionByNameInChain(FName(fn_name, FNAME_Find));
            if (!fn)
            {
                return false;
            }
            obj->ProcessEvent(fn, &params);
            return true;
        }

        inline auto children_count(UObject* panel) -> int32_t
        {
            ParamsGetChildrenCount p{};
            return call(panel, L"GetChildrenCount", p) ? p.ReturnValue : 0;
        }

        inline auto child_at(UObject* panel, int32_t i) -> UObject*
        {
            ParamsGetChildAt p{i, nullptr};
            return call(panel, L"GetChildAt", p) ? p.ReturnValue : nullptr;
        }

        inline auto widget_name(UObject* w) -> std::wstring
        {
            return w ? w->GetName() : std::wstring{};
        }

        // World-space actor location via K2_GetActorLocation (FVector return).
        inline auto actor_location(UObject* actor, double& x, double& y, double& z) -> bool
        {
            ParamsGetActorLocation p{};
            if (!call(actor, L"K2_GetActorLocation", p))
            {
                return false;
            }
            x = p.ReturnValue.X;
            y = p.ReturnValue.Y;
            z = p.ReturnValue.Z;
            return true;
        }

        inline auto class_name(UObject* w) -> std::wstring
        {
            return (w && w->GetClassPrivate()) ? w->GetClassPrivate()->GetName() : std::wstring{};
        }

        inline auto find_descendant(UObject* w, const std::wstring& name, int depth = 0) -> UObject*
        {
            if (!w || depth > 8)
            {
                return nullptr;
            }
            if (widget_name(w) == name)
            {
                return w;
            }
            const int32_t n = children_count(w);
            for (int32_t i = 0; i < n; ++i)
            {
                if (auto* r = find_descendant(child_at(w, i), name, depth + 1))
                {
                    return r;
                }
            }
            return nullptr;
        }

        // Canvas slot offsets: LayoutData.Offsets (FMargin, 4 floats) leads the struct.
        inline auto slot_position(UObject* widget, double& x, double& y) -> bool
        {
            if (!widget)
            {
                return false;
            }
            auto** slot = widget->GetValuePtrByPropertyNameInChain<UObject*>(STR("Slot"));
            if (!slot || !*slot)
            {
                return false;
            }
            auto* layout = (*slot)->GetValuePtrByPropertyNameInChain<float>(STR("LayoutData"));
            if (!layout)
            {
                return false;
            }
            x = layout[0];   // Offsets.Left
            y = layout[1];   // Offsets.Top
            return true;
        }
    } // namespace Engine


    // ----------------------------------------------------------- dot styling
    // Round dots without any texture: FSlateBrush.DrawAs = RoundedBox with a
    // fixed corner radius, written via reflection-resolved offsets.
    namespace Style
    {
        struct Offsets
        {
            int32_t draw_as = -1, outline = -1, radii = -1, rounding = -1, tint = -1;
            int32_t image_size = -1;
            // Within the OutlineSettings sub-struct: Color (FSlateColor) and Width, for
            // drawing a ring border on a RoundedBox. Optional -- resolve() does not gate
            // `resolved` on them, so a build missing them still gets fills.
            int32_t ocolor = -1, owidth = -1;
            bool resolved = false;
        };

        // The panel's one accent. Every checkbox and every row label uses it:
        // the swatch is not a colour legend, so it does not carry the layer's
        // colour -- the label already names the layer, and per-layer colour on
        // a near-black panel (0.02,0.02,0.04) is unreadable at the dark end
        // (Coal 0x202020, Oil 0x140A0A). Layer colour lives on the map dots.
        // Same gold as the Eggs row and the live egg dots.
        inline constexpr float kAccentR = 1.0f;
        inline constexpr float kAccentG = 0.82f;
        inline constexpr float kAccentB = 0.15f;

        // Panel legend swatch, left of each checkbox. Slightly larger than the
        // 14px box so an icon is actually readable at a glance.
        inline constexpr double kSwatchPx = 16.0;

        // Two icon families, told apart by their name prefix:
        //
        //   T_itemicon_*  full-colour item art, /Game/Others/InventoryItemIcon/Texture/
        //   T_icon_*      monochrome UI glyph,  /Game/Pal/Texture/UI/IngameMenu/
        //
        // Item art is drawn untinted -- coal is meant to look like coal. A glyph
        // carries no colour of its own, so it takes the layer's, which also keeps
        // it consistent with that layer's legend.
        inline auto icon_is_glyph(const wchar_t* icon) -> bool
        {
            return icon && std::wstring_view(icon).starts_with(L"T_icon_");
        }

        // Vanilla compass art that carries its OWN colours and a dark outline, so it reads on
        // any terrain untinted. Decoded from the pak (DXT5 top mip, 2026-11-26): these are
        // framed / outlined; dungeon, boss, Search_Treasure, Search_Junk, camp and pal_rare
        // are flat WHITE silhouettes with no outline and must take the layer colour, or they
        // draw as plain white blobs (Kenny: "some of the icons are just white").
        inline auto icon_is_framed(const wchar_t* icon) -> bool
        {
            if (!icon)
            {
                return false;
            }
            static constexpr const wchar_t* kFramed[] = {
                L"T_icon_compass_tower",       L"T_icon_compass_FTtower",     L"T_icon_compass_FTUnlockMap",
                L"T_icon_compass_BossGate",    L"T_icon_compass_KeyBoss",     L"T_icon_compass_EnemyCamp",
                L"T_icon_compass_TreasureMap_01", L"T_icon_Compass_Quest_0",  L"T_icon_compass_camp",
                L"T_icon_compass_Teleport",    L"T_icon_compass_Bounty",
            };
            const std::wstring_view n{icon};
            for (const auto* f : kFramed)
            {
                if (n == f)
                {
                    return true;
                }
            }
            return false;
        }

        // Colours in cairn_data.hpp are authored as 8-bit sRGB (what you'd type in
        // a paint program). UMG's SetColorAndOpacity treats its FLinearColor as
        // *linear* and re-applies the sRGB gamma curve on display, so a byte handed
        // straight through renders washed out -- measured: Outpost (255,60,60) came
        // out (254,135,135). Undo the curve once here so the round trip lands on the
        // authored colour. 255 maps to 1.0, so untinted white item art is unchanged.
        // Alpha is linear; do NOT pass it through this.
        // Same correction for a colour authored as 0..1 sRGB floats (the live-layer constants).
        inline auto srgbf(const Engine::FLinearColor_& c) -> Engine::FLinearColor_
        {
            auto f = [](float s) { return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f); };
            return {f(c.R), f(c.G), f(c.B), c.A};
        }

        inline auto srgb8(uint8_t c) -> float
        {
            const float s = c / 255.0f;
            return s <= 0.04045f ? s / 12.92f : std::pow((s + 0.055f) / 1.055f, 2.4f);
        }

        inline auto icon_dir(const wchar_t* icon) -> const wchar_t*
        {
            if (!icon)
            {
                return nullptr;
            }
            const std::wstring_view n{icon};
            if (n.starts_with(L"T_itemicon_"))
            {
                return L"/Game/Others/InventoryItemIcon/Texture/";
            }
            // Must precede the T_icon_ rule below: the compass/map family shares that
            // prefix but lives in UI/InGame, not UI/IngameMenu. Ordered the other way
            // round these resolve to a package that does not exist and the load fails
            // silently -- a dot with no icon, which looks like every other icon bug.
            // T_icon_Compass_Quest_* is spelled with a capital C in the pak; T_icon_pal_rare
            // is the one T_icon_pal_* glyph we use and it lives in InGame, not IngameMenu.
            if (n.starts_with(L"T_icon_compass_") || n.starts_with(L"T_icon_Compass_") ||
                n.starts_with(L"T_icon_map_") || n == L"T_icon_pal_rare")
            {
                return L"/Game/Pal/Texture/UI/InGame/";
            }
            // A Pal's own face, T_<CharacterID>_icon_normal (the tracked-Pal dots).
            if (n.starts_with(L"T_") && n.ends_with(L"_icon_normal"))
            {
                return L"/Game/Pal/Texture/PalIcon/Normal/";
            }
            if (n.starts_with(L"T_icon_"))
            {
                return L"/Game/Pal/Texture/UI/IngameMenu/";
            }
            return nullptr;
        }

        inline auto resolve(Offsets& off) -> bool
        {
            if (off.resolved)
            {
                return true;
            }
            auto* brush_struct =
                UObjectGlobals::StaticFindObject<UStruct*>(nullptr, nullptr, STR("/Script/SlateCore.SlateBrush"));
            auto* outline_struct = UObjectGlobals::StaticFindObject<UStruct*>(
                nullptr, nullptr, STR("/Script/SlateCore.SlateBrushOutlineSettings"));
            if (!brush_struct || !outline_struct)
            {
                return false;
            }
            for (FProperty* prop : brush_struct->ForEachProperty())
            {
                if (prop->GetName() == STR("DrawAs"))
                {
                    off.draw_as = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("OutlineSettings"))
                {
                    off.outline = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("TintColor"))
                {
                    off.tint = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("ImageSize"))
                {
                    off.image_size = prop->GetOffset_Internal();
                }
            }
            for (FProperty* prop : outline_struct->ForEachProperty())
            {
                if (prop->GetName() == STR("CornerRadii"))
                {
                    off.radii = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("RoundingType"))
                {
                    off.rounding = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("Color"))
                {
                    off.ocolor = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("Width"))
                {
                    off.owidth = prop->GetOffset_Internal();
                }
            }
            off.resolved = off.draw_as >= 0 && off.outline >= 0 && off.radii >= 0 && off.rounding >= 0;
            return off.resolved;
        }

        // paint a raw FSlateBrush block as a tinted rounded box, optionally with a ring
        // border (border_w > 0) in (br,bg,bb,ba) -- for the active-pill highlight.
        inline auto paint_brush(uint8_t* brush, const Offsets& off, float r, float g, float b, float a,
                                double radius, double border_w = 0.0, float br = 0.0f, float bg = 0.0f,
                                float bb = 0.0f, float ba = 1.0f) -> void
        {
            brush[off.draw_as] = 4;   // RoundedBox
            uint8_t* outline = brush + off.outline;
            outline[off.rounding] = 0;   // FixedRadius
            auto* radii = reinterpret_cast<double*>(outline + off.radii);
            radii[0] = radii[1] = radii[2] = radii[3] = radius;
            if (off.owidth >= 0)
            {
                *reinterpret_cast<float*>(outline + off.owidth) = static_cast<float>(border_w);
            }
            if (border_w > 0.0 && off.ocolor >= 0)
            {
                auto* oc = reinterpret_cast<float*>(outline + off.ocolor);
                oc[0] = br;
                oc[1] = bg;
                oc[2] = bb;
                oc[3] = ba;
                *(outline + off.ocolor + 0x10) = 0;   // FSlateColor ColorUseRule = UseColor_Specified
            }
            if (off.tint >= 0)
            {
                // FSlateColor: FLinearColor SpecifiedColor leads the struct
                auto* col = reinterpret_cast<float*>(brush + off.tint);
                col[0] = r;
                col[1] = g;
                col[2] = b;
                col[3] = a;
            }
        }

        // Style a runtime CheckBox so it is visible AND clickable in a shipped
        // game (default brushes are stripped -> 0px invisible). Unchecked =
        // dark box, checked = accent gold; hovered/pressed mirror them. Gold
        // against the dark box is a luminance gap of 0.81 vs 0.12, so the
        // on/off state is unmistakable on every row.
        inline auto make_checkbox(UObject* cb) -> void
        {
            static Offsets off;
            if (!resolve(off) || off.tint < 0)
            {
                return;
            }
            static int32_t style_off = -1;
            static int32_t f_unchecked = -1, f_unhover = -1, f_unpress = -1;
            static int32_t f_checked = -1, f_chkhover = -1, f_chkpress = -1;
            if (style_off < 0)
            {
                if (auto* cb_class = cb->GetClassPrivate())
                {
                    for (FProperty* p : cb_class->ForEachPropertyInChain())
                    {
                        if (p->GetName() == STR("WidgetStyle"))
                        {
                            style_off = p->GetOffset_Internal();
                        }
                    }
                }
                auto* cbs = UObjectGlobals::StaticFindObject<UStruct*>(nullptr, nullptr,
                                                                       STR("/Script/SlateCore.CheckBoxStyle"));
                if (cbs)
                {
                    for (FProperty* p : cbs->ForEachProperty())
                    {
                        const auto n = p->GetName();
                        if (n == STR("UncheckedImage")) f_unchecked = p->GetOffset_Internal();
                        else if (n == STR("UncheckedHoveredImage")) f_unhover = p->GetOffset_Internal();
                        else if (n == STR("UncheckedPressedImage")) f_unpress = p->GetOffset_Internal();
                        else if (n == STR("CheckedImage")) f_checked = p->GetOffset_Internal();
                        else if (n == STR("CheckedHoveredImage")) f_chkhover = p->GetOffset_Internal();
                        else if (n == STR("CheckedPressedImage")) f_chkpress = p->GetOffset_Internal();
                    }
                }
            }
            if (style_off < 0 || f_unchecked < 0 || f_checked < 0)
            {
                return;
            }
            auto* style = cb->GetValuePtrByPropertyNameInChain<uint8_t>(STR("WidgetStyle"));
            if (!style)
            {
                return;
            }
            auto dark = [&](int32_t f) {
                if (f >= 0) paint_brush(style + f, off, 0.12f, 0.12f, 0.14f, 1.0f, 3.0);
            };
            auto accent = [&](int32_t f) {
                if (f >= 0) paint_brush(style + f, off, kAccentR, kAccentG, kAccentB, 1.0f, 3.0);
            };
            dark(f_unchecked);
            dark(f_unhover);
            dark(f_unpress);
            accent(f_checked);
            accent(f_chkhover);
            accent(f_chkpress);
        }

        // Resolve the CheckBoxStyle brush-field offsets once (shared by make_checkbox /
        // make_pill). Returns false if the reflection is unavailable.
        inline auto checkbox_style_offsets(UObject* cb, int32_t& style_off, int32_t f[6]) -> bool
        {
            static int32_t s_style = -1, s_f[6] = {-1, -1, -1, -1, -1, -1};
            if (s_style < 0)
            {
                if (auto* cb_class = cb->GetClassPrivate())
                {
                    for (FProperty* p : cb_class->ForEachPropertyInChain())
                    {
                        if (p->GetName() == STR("WidgetStyle"))
                        {
                            s_style = p->GetOffset_Internal();
                        }
                    }
                }
                auto* cbs = UObjectGlobals::StaticFindObject<UStruct*>(nullptr, nullptr,
                                                                       STR("/Script/SlateCore.CheckBoxStyle"));
                if (cbs)
                {
                    for (FProperty* p : cbs->ForEachProperty())
                    {
                        const auto n = p->GetName();
                        if (n == STR("UncheckedImage")) s_f[0] = p->GetOffset_Internal();
                        else if (n == STR("UncheckedHoveredImage")) s_f[1] = p->GetOffset_Internal();
                        else if (n == STR("UncheckedPressedImage")) s_f[2] = p->GetOffset_Internal();
                        else if (n == STR("CheckedImage")) s_f[3] = p->GetOffset_Internal();
                        else if (n == STR("CheckedHoveredImage")) s_f[4] = p->GetOffset_Internal();
                        else if (n == STR("CheckedPressedImage")) s_f[5] = p->GetOffset_Internal();
                    }
                }
            }
            style_off = s_style;
            for (int i = 0; i < 6; ++i) f[i] = s_f[i];
            return s_style >= 0 && s_f[0] >= 0 && s_f[3] >= 0;
        }

        // Invisible, full-size clickable CheckBox: every brush transparent so nothing
        // shows, but the widget keeps its slot-sized HIT AREA. The CheckBox's own box
        // brush does NOT stretch to fill the cell (it draws a small box), so the pill card
        // + its ring are a separate Image behind (make_pill_bg); this catches the click
        // over the whole cell and drives the toggle poll.
        inline auto make_checkbox_clear(UObject* cb) -> void
        {
            static Offsets off;
            if (!resolve(off))
            {
                return;
            }
            int32_t style_off = -1, f[6];
            if (!checkbox_style_offsets(cb, style_off, f))
            {
                return;
            }
            auto* style = cb->GetValuePtrByPropertyNameInChain<uint8_t>(STR("WidgetStyle"));
            if (!style)
            {
                return;
            }
            for (int i = 0; i < 6; ++i)
            {
                if (f[i] >= 0) paint_brush(style + f[i], off, 0.0f, 0.0f, 0.0f, 0.0f, 6.0);
            }
        }

        // Draw a toggle PILL card on an Image that fills the whole cell: dim flat card
        // when off, brighter card with a bright TEAL ring when on (palworld.gg's selected
        // look). paint_brush sets the brush fill + outline directly, so leave the widget
        // tint white and the ring renders at full teal (not multiplied down).
        inline auto make_pill_bg(UObject* image_widget, bool active) -> void
        {
            static Offsets off;
            if (!resolve(off))
            {
                return;
            }
            auto* brush = image_widget->GetValuePtrByPropertyNameInChain<uint8_t>(STR("Brush"));
            if (!brush)
            {
                return;
            }
            if (active)
            {
                paint_brush(brush, off, 0.11f, 0.17f, 0.25f, 1.0f, 7.0, 2.5, 0.20f, 0.90f, 0.85f, 1.0f);
            }
            else
            {
                paint_brush(brush, off, 0.055f, 0.085f, 0.13f, 0.85f, 7.0);
            }
        }

        // shrink a TextBlock's font (FSlateFontInfo.Size) via reflection
        inline auto set_font_size(UObject* text_widget, int32_t size) -> void
        {
            static int32_t size_off = -1;
            if (size_off < 0)
            {
                auto* fi = UObjectGlobals::StaticFindObject<UStruct*>(nullptr, nullptr,
                                                                     STR("/Script/SlateCore.SlateFontInfo"));
                if (fi)
                {
                    for (FProperty* p : fi->ForEachProperty())
                    {
                        if (p->GetName() == STR("Size"))
                        {
                            size_off = p->GetOffset_Internal();
                        }
                    }
                }
            }
            if (size_off < 0)
            {
                return;
            }
            auto* font = text_widget->GetValuePtrByPropertyNameInChain<uint8_t>(STR("Font"));
            if (font)
            {
                *reinterpret_cast<int32_t*>(font + size_off) = size;
            }
        }

        // Switch a dot's brush from RoundedBox to the icon texture.
        //
        // ESlateBrushDrawType (verified against this build's own reflection dump,
        // ue4ss/CXXHeaderDump/SlateCore_enums.hpp):
        //     NoDrawType=0, Box=1, Border=2, Image=3, RoundedBox=4
        // Image is 3. Upstream wrote 0 here and commented it as Image -- 0 is
        // NoDrawType, whose entire job is to draw nothing, so every icon was
        // explicitly told not to render. Texture, ImageSize and tint were all
        // irrelevant: Slate short-circuits before reaching them.
        //
        // ImageSize is set explicitly because SetBrushFromTexture is called with
        // bMatchSize=false and so never writes it. A RoundedBox brush ignores
        // ImageSize; Image does not.
        inline auto make_image(UObject* image_widget, double size) -> void
        {
            static Offsets off;
            if (!resolve(off))
            {
                return;
            }
            auto* brush = image_widget->GetValuePtrByPropertyNameInChain<uint8_t>(STR("Brush"));
            if (!brush)
            {
                return;
            }
            if (off.image_size >= 0)
            {
                // FVector2D, 2 doubles under UE5 LWC (SlateCore.hpp: ImageSize @0x18)
                auto* dims = reinterpret_cast<double*>(brush + off.image_size);
                dims[0] = size;
                dims[1] = size;
            }
            brush[off.draw_as] = 3;   // ESlateBrushDrawType::Image
        }

        // radius defaults to 6 px (a lightly-rounded square, fine for tiny dots +
        // swatches). Pass half the widget's size for a TRUE circle at any size --
        // Slate clamps the corner radius to half the box, so a big radius = circle.
        //
        // border_w > 0 draws a ring outline in (br,bg,bb,ba) -- a map-pin border around
        // the fill. The outline Color is an FSlateColor (FLinearColor + ColorUseRule);
        // rule 0 = UseColor_Specified so the ring uses the given colour.
        inline auto make_round(UObject* image_widget, double radius = 6.0, double border_w = 0.0,
                               float br = 0.0f, float bg = 0.0f, float bb = 0.0f, float ba = 1.0f) -> void
        {
            static Offsets off;
            if (!resolve(off))
            {
                return;
            }
            auto* brush = image_widget->GetValuePtrByPropertyNameInChain<uint8_t>(STR("Brush"));
            if (!brush)
            {
                return;
            }
            brush[off.draw_as] = 4;   // ESlateBrushDrawType::RoundedBox
            uint8_t* outline = brush + off.outline;
            outline[off.rounding] = 0;   // ESlateBrushRoundingType::FixedRadius
            auto* radii = reinterpret_cast<double*>(outline + off.radii);
            radii[0] = radii[1] = radii[2] = radii[3] = radius;
            if (off.owidth >= 0)
            {
                *reinterpret_cast<float*>(outline + off.owidth) = static_cast<float>(border_w);
            }
            if (border_w > 0.0 && off.ocolor >= 0)
            {
                // FSlateColor: FLinearColor SpecifiedColor @0x00 + ColorUseRule @0x10.
                auto* col = reinterpret_cast<float*>(outline + off.ocolor);
                col[0] = br;
                col[1] = bg;
                col[2] = bb;
                col[3] = ba;
                *(outline + off.ocolor + 0x10) = 0;   // UseColor_Specified
            }
        }
    } // namespace Style

    // -------------------------------------------------- collected state (P1.5)
    // Truth source: PalPlayerRecordData's <X>ObtainForInstanceFlag arrays;
    // keys are the actors' LevelObjectInstanceId as 32-hex FName strings
    // (grounded live 2026-07-13, probe run).
    namespace Collected
    {
        struct Offsets
        {
            int32_t items = -1, key = -1, value = -1, item_size = 0;
            bool resolved = false;
        };

        // The record keeps its per-key values in replicated arrays of {Key, Value} items; the
        // BoolVal and IntVal families differ only in the value type, so one resolver serves
        // both, given the wrapper and item struct paths.
        inline auto resolve(Offsets& off, const wchar_t* wrapper_path, const wchar_t* item_path) -> bool
        {
            if (off.resolved)
            {
                return true;
            }
            auto* wrapper_struct = UObjectGlobals::StaticFindObject<UStruct*>(nullptr, nullptr, wrapper_path);
            auto* item_struct = UObjectGlobals::StaticFindObject<UStruct*>(nullptr, nullptr, item_path);
            if (!wrapper_struct || !item_struct)
            {
                return false;
            }
            for (FProperty* prop : wrapper_struct->ForEachProperty())
            {
                if (prop->GetName() == STR("Items"))
                {
                    off.items = prop->GetOffset_Internal();
                }
            }
            for (FProperty* prop : item_struct->ForEachProperty())
            {
                if (prop->GetName() == STR("Key"))
                {
                    off.key = prop->GetOffset_Internal();
                }
                if (prop->GetName() == STR("Value"))
                {
                    off.value = prop->GetOffset_Internal();
                }
            }
            off.item_size = item_struct->GetStructureSize();
            off.resolved = off.items >= 0 && off.key >= 0 && off.value >= 0 && off.item_size > 0;
            return off.resolved;
        }

        // FNames ignore case, but their text keeps whichever case the process saw first, so
        // the same key can read differently on two machines. Compare keys in upper case
        // (guid_key already is).
        inline auto fold(std::wstring key) -> std::wstring
        {
            for (auto& c : key)
            {
                if (c >= L'a' && c <= L'z')
                {
                    c = static_cast<wchar_t>(c - L'a' + L'A');
                }
            }
            return key;
        }

        inline auto resolve(Offsets& off) -> bool
        {
            return resolve(off, STR("/Script/Pal.PalPlayerRecordDataRepInfoArrayThreadSafe_BoolVal"),
                           STR("/Script/Pal.PalPlayerRecordDataRepInfoThreadSafe_BoolVal"));
        }

        // union of all true-flag keys across the relic/note arrays.
        // `ctx`: any live object in the player's world (a cached controller); without one
        // a controller is found the slow way, by walking the whole object array.
        inline auto gather(std::unordered_set<std::wstring>& out, UObject* ctx = nullptr) -> bool
        {
            static Offsets off;
            if (!resolve(off))
            {
                return false;
            }
            auto* util_cdo =
                UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/Pal.Default__PalUtility"));
            auto* world_ctx = ctx ? ctx : UObjectGlobals::FindFirstOf(STR("PalPlayerController"));
            if (!util_cdo || !world_ctx)
            {
                return false;
            }
            struct
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } rec{world_ctx, nullptr};
            if (!Engine::call(util_cdo, L"GetLocalRecordData", rec) || !rec.ReturnValue)
            {
                return false;
            }
            static const wchar_t* kFlagArrays[] = {
                STR("RelicObtainForInstanceFlag_CapturePower"),
                STR("RelicObtainForInstanceFlag_HungerReduction"),
                STR("RelicObtainForInstanceFlag_SwimSpeed"),
                STR("RelicObtainForInstanceFlag_FoodDecayReduction"),
                STR("RelicObtainForInstanceFlag_JumpPower"),
                STR("RelicObtainForInstanceFlag_GliderSpeed"),
                STR("RelicObtainForInstanceFlag_ClimbSpeed"),
                STR("RelicObtainForInstanceFlag_StatusAilmentResist"),
                STR("RelicObtainForInstanceFlag_StaminaReduction"),
                STR("RelicObtainForInstanceFlag_SphereHoming"),
                STR("RelicObtainForInstanceFlag_ExpBonus"),
                STR("RelicObtainForInstanceFlag_RainbowPassiveRate"),
                STR("RelicObtainForInstanceFlag_MoveSpeed"),
                STR("NoteObtainForInstanceFlag"),
            };
            out.clear();
            for (const auto* arr_name : kFlagArrays)
            {
                auto* wrapper = rec.ReturnValue->GetValuePtrByPropertyNameInChain<uint8_t>(arr_name);
                if (!wrapper)
                {
                    continue;
                }
                struct RawArray
                {
                    uint8_t* data;
                    int32_t num;
                    int32_t max;
                };
                const auto* arr = reinterpret_cast<const RawArray*>(wrapper + off.items);
                for (int32_t i = 0; i < arr->num; ++i)
                {
                    const uint8_t* item = arr->data + static_cast<size_t>(i) * off.item_size;
                    if (*(item + off.value) == 0)
                    {
                        continue;
                    }
                    const auto* key = reinterpret_cast<const FName*>(item + off.key);
                    out.insert(fold(key->ToString()));
                }
            }
            return true;
        }

        inline auto guid_key(const uint32_t g[4]) -> std::wstring
        {
            wchar_t buf[36];
            swprintf(buf, 36, L"%08X%08X%08X%08X", g[0], g[1], g[2], g[3]);
            return buf;
        }

        // The LOCAL player's UNLOCKED fast-travel points: FastTravelPointUnlockFlag
        // (Pal.hpp:32008, same FPalPlayerRecordDataRepInfoArrayThreadSafe_BoolVal family as the
        // relic/note flags), keyed by the point's FastTravelPointID FName. This is PER-PLAYER
        // and replicated to the client -- unlike UPalLocationPointFastTravel::IsUnlockMapPoint,
        // whose bUnlockMapPoint is a world/host flag that on a dedicated server reports only the
        // ~22 auto-opened points, so towers the player personally unlocked still read "locked".
        // Same record + walk as gather(), one array.
        inline auto gather_ft_unlocked(std::unordered_set<std::wstring>& out, UObject* ctx = nullptr) -> bool
        {
            static Offsets off;
            if (!resolve(off))
            {
                return false;
            }
            auto* util_cdo =
                UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/Pal.Default__PalUtility"));
            auto* world_ctx = ctx ? ctx : UObjectGlobals::FindFirstOf(STR("PalPlayerController"));
            if (!util_cdo || !world_ctx)
            {
                return false;
            }
            struct
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } rec{world_ctx, nullptr};
            if (!Engine::call(util_cdo, L"GetLocalRecordData", rec) || !rec.ReturnValue)
            {
                return false;
            }
            auto* wrapper =
                rec.ReturnValue->GetValuePtrByPropertyNameInChain<uint8_t>(STR("FastTravelPointUnlockFlag"));
            if (!wrapper)
            {
                return false;
            }
            struct RawArray
            {
                uint8_t* data;
                int32_t num;
                int32_t max;
            };
            const auto* arr = reinterpret_cast<const RawArray*>(wrapper + off.items);
            out.clear();
            for (int32_t i = 0; i < arr->num; ++i)
            {
                const uint8_t* item = arr->data + static_cast<size_t>(i) * off.item_size;
                if (*(item + off.value) == 0)
                {
                    continue;
                }
                const auto* key = reinterpret_cast<const FName*>(item + off.key);
                out.insert(key->ToString());
            }
            return true;
        }

        // The LOCAL player's SOLVED schematic puzzle towers: ItemPickupObtainForInstanceFlag
        // (Pal.hpp:32007), the same per-instance bool-array family as the relic/note flags,
        // keyed by each tower's LevelObjectInstanceId GUID. Lets the Schematic layer drop the
        // towers already looted, so the map shows only what is still out there.
        //
        // `ctx` is any live object in the player's world (the caller's cached controller).
        // Without one, a controller is found the slow way: a full object-array walk.
        inline auto gather_itempickup(std::unordered_set<std::wstring>& out, UObject* ctx = nullptr) -> bool
        {
            static Offsets off;
            if (!resolve(off))
            {
                return false;
            }
            auto* util_cdo =
                UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/Pal.Default__PalUtility"));
            auto* world_ctx = ctx ? ctx : UObjectGlobals::FindFirstOf(STR("PalPlayerController"));
            if (!util_cdo || !world_ctx)
            {
                return false;
            }
            struct
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } rec{world_ctx, nullptr};
            if (!Engine::call(util_cdo, L"GetLocalRecordData", rec) || !rec.ReturnValue)
            {
                return false;
            }
            auto* wrapper =
                rec.ReturnValue->GetValuePtrByPropertyNameInChain<uint8_t>(STR("ItemPickupObtainForInstanceFlag"));
            if (!wrapper)
            {
                return false;
            }
            struct RawArray
            {
                uint8_t* data;
                int32_t num;
                int32_t max;
            };
            const auto* arr = reinterpret_cast<const RawArray*>(wrapper + off.items);
            out.clear();
            for (int32_t i = 0; i < arr->num; ++i)
            {
                const uint8_t* item = arr->data + static_cast<size_t>(i) * off.item_size;
                if (*(item + off.value) == 0)
                {
                    continue;
                }
                const auto* key = reinterpret_cast<const FName*>(item + off.key);
                out.insert(key->ToString());
            }
            return true;
        }

        // Lower-cased species key for a CharacterID. An alpha in the wild is
        // "BOSS_<Species>" (a predator "PREDATOR_<Species>") but is the same Paldeck entry,
        // and the game is not consistent about letter case between tables.
        inline auto species_key(std::wstring id) -> std::wstring
        {
            for (auto& ch : id)
            {
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
            for (const wchar_t* prefix : {L"boss_", L"predator_"})
            {
                const size_t n = std::wcslen(prefix);
                if (id.compare(0, n, prefix) == 0)
                {
                    id.erase(0, n);
                }
            }
            return id;
        }

        // The LOCAL player's capture count per species: PalCaptureCount (Pal.hpp:31978), an
        // IntVal array of the same replicated-record family as the flag arrays above, keyed
        // by CharacterID. A species never caught has no entry at all. `ctx` is required --
        // this is polled, so it must never fall back to an object-array walk.
        inline auto gather_capture_counts(std::unordered_map<std::wstring, int32_t>& out, UObject* ctx) -> bool
        {
            static Offsets off;
            if (!ctx || !resolve(off, STR("/Script/Pal.PalPlayerRecordDataRepInfoArrayThreadSafe_IntVal"),
                                 STR("/Script/Pal.PalPlayerRecordDataRepInfoThreadSafe_IntVal")))
            {
                return false;
            }
            auto* util_cdo =
                UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/Pal.Default__PalUtility"));
            if (!util_cdo)
            {
                return false;
            }
            struct
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } rec{ctx, nullptr};
            if (!Engine::call(util_cdo, L"GetLocalRecordData", rec) || !rec.ReturnValue)
            {
                return false;
            }
            auto* wrapper = rec.ReturnValue->GetValuePtrByPropertyNameInChain<uint8_t>(STR("PalCaptureCount"));
            if (!wrapper)
            {
                return false;
            }
            struct RawArray
            {
                uint8_t* data;
                int32_t num;
                int32_t max;
            };
            const auto* arr = reinterpret_cast<const RawArray*>(wrapper + off.items);
            out.clear();
            for (int32_t i = 0; i < arr->num; ++i)
            {
                const uint8_t* item = arr->data + static_cast<size_t>(i) * off.item_size;
                const auto* key = reinterpret_cast<const FName*>(item + off.key);
                // Keep the larger count if two spellings of one species both appear.
                int32_t& slot = out[species_key(key->ToString())];
                slot = std::max(slot, *reinterpret_cast<const int32_t*>(item + off.value));
            }
            return true;
        }
    } // namespace Collected

    // ---------------------------------------------------------------- the mod
    class Mod final : public RC::CppUserModBase
    {
        bool m_unreal_ready = false;
        std::chrono::steady_clock::time_point m_last_tick{};

        // per-map-body state (SPEC 2.4): pool keyed by the live canvas
        std::wstring m_canvas_full_name;
        UObject* m_layer_canvas = nullptr;                 // our own CanvasPanel
        int32_t m_layer_canvas_idx = -1;                   // its object-array slot, for slot_live()
        UObject* m_layer_slot = nullptr;                   // its canvas slot
        uint8_t m_mask_geom[64] = {};                      // last-seen mask LayoutData
        // layer ids: 0..N-1 = Data::kLayers index; 1000 = effigies, 1001 = notes,
        // 1002 = live eggs (no static positions; enumerated from loaded actors)
        static constexpr int kEffigyLayer = 1000;
        static constexpr int kNoteLayer = 1001;
        static constexpr int kEggLayer = 1002;
        // These three sit outside kLayers, so save_settings' loop over kLayers never
        // saw them and their toggles silently reset every launch. They need their own
        // settings keys. Keys are stable ids -- do not rename (a rename reads as an
        // unknown key and the toggle reverts to its default).
        struct ExtraLayer
        {
            int id;
            const wchar_t* key;
        };
        // Live POI layers: read from the game's own location points, so unlike every
        // layer above they carry no embedded coordinates at all. See place_live_pois.
        static constexpr int kFastTravelLayer = 1003;
        static constexpr int kTowerLayer = 1004;
        static constexpr int kSealedLayer = 1005;
        // Track-one-Pal species layer: no static data either -- spawn points are
        // joined live from the two spawner DataTables at map-open (see
        // place_tracked_pal). One layer, retargeted by the TrackPal setting.
        static constexpr int kPalSpeciesLayer = 1006;
        // The compass icon family (/Game/Pal/Texture/UI/InGame/) -- vanilla's own art
        // for exactly these points. Not codegen'd: these layers have no static data.
        static constexpr const wchar_t* kFastTravelIcon = L"T_icon_compass_FTtower";
        static constexpr const wchar_t* kTowerIcon = L"T_icon_compass_tower";
        static constexpr const wchar_t* kSealedIcon = L"T_icon_compass_BossGate";
        // Dungeon caves (Build 1.7): the entrance actors (APalDungeonEntrance), streamed near
        // the player -- census: 18 loaded; PalDungeonPointMarker=0 and the subsystem TMap=0.
        static constexpr int kDungeonLayer = 1007;
        static constexpr const wchar_t* kDungeonIcon = L"T_icon_compass_dungeon";
        // Boss dungeons: the FIXED instances (APalDungeonFixedEntrance, BP_DungeonFixedEntrance_*
        // -- 18 placed in MainWorld_5, all always loaded). FindAllOf(PalDungeonEntrance) matches
        // subclasses, so they used to fill the Dungeon layer (every open read "18 of 18") and
        // crowd out the random caves (BP_DungeonEntrance_*), which only replicate when near.
        // Same scan, split by class (is_fixed_entrance). Key-boss art: in UI/InGame, checked
        // against the pak index (a missing name would disable every icon).
        static constexpr int kBossDungeonLayer = 1012;
        static constexpr const wchar_t* kBossDungeonIcon = L"T_icon_compass_KeyBoss";
        // Lucky (rare "shiny") wild Pals (Build B): live scan of PalCharacter actors filtered
        // by IsRarePal, nearest-only. No static positions -- they wander + spawn/despawn.
        static constexpr int kLuckyLayer = 1008;
        // Sparkle glyph (vanilla's rare-Pal mark), tinted gold. Was icon-less: a plain gold
        // circle nobody could place (Kenny 2026-11-26).
        static constexpr const wchar_t* kLuckyIcon = L"T_icon_pal_rare";
        // User waypoint (F3): a single sticky "go here" target injected onto the compass. No
        // static data and no map dot in v1 -- it lives only on the compass strip.
        static constexpr int kWaypointLayer = 1009;
        // Map-pin glyph, tinted magenta; was a plain magenta circle on the compass.
        static constexpr const wchar_t* kWaypointIcon = L"T_icon_compass_00";
        // Schematic puzzle towers: ABP_LevelObject_ItemPickupTower_C -- the ancient-shrine
        // pedestals whose panel puzzle rewards a Blueprint_* item (the "Schematic" the UI
        // names). World-partition streamed like dungeons, so FindAllOf returns the nearby
        // ones; no static location table exists. Reward icon = the generic blueprint art.
        static constexpr int kSchematicLayer = 1010;
        static constexpr const wchar_t* kSchematicIcon = L"T_itemicon_Material_Blueprint";
        static constexpr Engine::FLinearColor_ kSchematicColor{0.35f, 0.80f, 1.0f, 1.0f};   // tech sky-blue
        static constexpr size_t kSchematicMaxDots = 20;
        // "Catch" layer: the nearest wild Pal of a species the player has caught fewer than
        // CatchBelow of (default 5). Live scan of the same PalCharacter list as Lucky,
        // nearest-only, compass + minimap. Marked with a Pal Sphere -- the item art lives
        // in the same pak folder as every other item icon here, so it cannot trip the
        // all-or-nothing icon load.
        static constexpr int kCatchLayer = 1011;
        static constexpr const wchar_t* kCatchIcon = L"T_itemicon_PalSphere";
        static constexpr Engine::FLinearColor_ kCatchColor{0.45f, 0.85f, 1.0f, 1.0f};
        // Hunting grounds: the few places where the most species still under CatchBelow can
        // spawn (see cairn_hunt.hpp and place_hunt). Bounty art: in UI/InGame, checked
        // against the pak index.
        static constexpr int kHuntLayer = 1013;
        static constexpr const wchar_t* kHuntIcon = L"T_icon_compass_Bounty";
        static constexpr Engine::FLinearColor_ kHuntColor{1.0f, 0.62f, 0.20f, 1.0f};
        static constexpr double kHuntDotPx = 40.0;

        static constexpr ExtraLayer kExtraLayers[] = {
            {kEffigyLayer, L"Effigies"},      {kNoteLayer, L"Notes"},   {kEggLayer, L"Eggs"},
            {kFastTravelLayer, L"FastTravel"}, {kTowerLayer, L"Tower"}, {kSealedLayer, L"SealedRealm"},
            {kPalSpeciesLayer, L"Pal"}, {kDungeonLayer, L"Dungeon"}, {kLuckyLayer, L"Lucky"},
            {kWaypointLayer, L"Waypoint"}, {kSchematicLayer, L"Schematic"}, {kCatchLayer, L"Catch"},
            {kBossDungeonLayer, L"BossDungeon"}, {kHuntLayer, L"Hunt"}};
        // Dynamic panel label for the Pal layer ("Pal: <name>"); a member so its
        // c_str() outlives the panel build. Rebuilt in panel_items from g_track_pal.
        std::wstring m_pal_label = L"Pal";
        std::wstring m_catch_label = L"Pals: under 5 caught";   // same, for the Catch row
        // In-game Pal picker (#40, redesigned 2026-07-19): pick ONE species to track,
        // by REAL localized name, from an A-Z letter-filtered list under the PALS
        // category. The trackable set is enumerated live from DT_PalWildSpawner (every
        // distinct Pal_1/2/3 name); display names come from build_pal_display(). The rows
        // are ordinary panel rows carrying RESERVED ids (below), so they ride the existing
        // m_panel_rows / poll_panel path -- no new widget pool. A species click edits the
        // STAGED tracked Pal (handle_pal_pick), applied to the map only on Apply.
        std::vector<std::wstring> m_pal_species;    // distinct trackable species (internal names, sorted)
        std::vector<std::wstring> m_pal_row_labels;  // backs the species rows' const wchar_t* (rebuilt per panel_items)
        // Reserved panel-row ids for the picker -- above every real layer id (kLayers
        // 0..~21, extra layers 1000..1006), so they never collide. kPalPagePrev is kept
        // only as the low end of the Pal-pick band (paging itself is gone).
        static constexpr int kPalPagePrev = 19990;   // band floor for is_pal_pick_id
        static constexpr int kPalPickBase = 20000;   // ..20999: species row = base + filtered index
        // Hard cap on species rows rendered at once. The wild-spawner table yields ~482
        // "species" (variants + non-pal spawner entries), and one letter clustered to ~197
        // -> a 262-row panel that spiked Slate and crashed (Kenny, 2026-07-19). A single
        // layout near ~56 rows is known safe; the rail is ~26, so cap the list well under.
        // It is a PAGE size now (2026-10-18): 14 rows + the search line, a full 26-letter
        // rail + Del/All chips and the 3-item pager come to ~52, under that ~56.
        static constexpr size_t kPalListMax = 14;
        // Effigy relic-type picker ids (#43): 13 types + "All", no paging (short list).
        // A separate band from the Pal picker so poll routing is unambiguous.
        static constexpr int kRelicAll = 21000;       // "All types"
        static constexpr int kRelicPickBase = 21001;  // ..21013: id = base + EPalRelicType
        // Config-menu control ids (2026-07-19), a band above every pick id. The panel is
        // now a launcher button that opens a staged config menu; the map only re-applies
        // on Apply. These drive open/apply/cancel + the A-Z letter filter for the Pal list.
        static constexpr int kMenuOpen = 22001;    // launcher -> open the menu
        static constexpr int kMenuApply = 22002;   // commit staged edits -> map
        static constexpr int kMenuCancel = 22003;  // discard staged edits
        static constexpr int kLetterAll = 22010;   // clear the letter filter + search (also the search-line id)
        static constexpr int kPalShowAll = 22011;  // "All" chip: list every species, paged
        static constexpr int kPalBackspace = 22012; // "Del" chip: drop the last tapped letter
        static constexpr int kPalPrev = 22030;     // Pal list: previous page
        static constexpr int kPalNext = 22031;     // Pal list: next page
        static constexpr int kPalPageInfo = 22032; // Pal list: "Page x of y" / no-match line (inert)
        static constexpr int kTabBase = 22020;     // ..22022: config-modal tab select (Layers/Effigies/Pals)
        static constexpr int kLetterBase = 22100;  // ..22125: filter Pal list by A..Z (base + c-'A')
        static auto is_pal_pick_id(int id) -> bool { return id >= kPalPagePrev && id < kRelicAll; }
        static auto is_relic_pick_id(int id) -> bool { return id >= kRelicAll && id < 22000; }
        // Is any effigy of this type placed in the world? Move Speed (Mimog Effigy) has none:
        // guides say it comes from catching 5 of a species. A filter for it only ever shows
        // an empty map, which reads as "all collected".
        static auto relic_type_placed(int t) -> bool
        {
            return t >= 0 && t < Data::kRelicTypeCount &&
                   std::find(std::begin(Data::kEffigyType), std::end(Data::kEffigyType),
                             static_cast<uint8_t>(t)) != std::end(Data::kEffigyType);
        }
        static auto is_menu_ctrl_id(int id) -> bool { return id >= 22000 && id < 23000; }
        // Dynamic label for the EFFIGIES toggle row ("Effigies: <type>"); member so its
        // c_str() outlives the panel build, like m_pal_label.
        std::wstring m_relic_label = L"Effigies";

        // --- Config-menu redesign (2026-07-19) ---
        // The always-open legend became a launcher button; clicking it opens a staged
        // config menu. Layer toggles, the tracked Pal, and the effigy filter are edited
        // in STAGED copies; the map only re-applies when Kenny hits Apply (so a dense
        // layer's churn happens once, on confirm, not per click -- also closes the
        // live-toggle crash surface). Cancel throws the staged copies away.
        bool m_menu_open = false;
        int m_active_tab = 0;   // config modal: 0 = Layers, 1 = Effigies, 2 = Pals
        std::unordered_map<int, bool> m_stage_layer_on;   // staged layer toggles (seeded from committed on open)
        std::wstring m_stage_pal;               // staged tracked species (internal name)
        int m_stage_relic = -1;                 // staged effigy-type filter
        std::wstring m_pal_filter;              // active A-Z letter filter (upper); "*" = every species
        std::wstring m_pal_query;               // letters tapped on the rail (lowercase); non-empty = search
        size_t m_pal_page = 0;                  // page of the current Pal list (kPalListMax rows each)
        // Localized display names, internal -> display (SheepBall -> Lamball). Resolved
        // once per session via UPalMasterDataTablesUtility::GetLocalizedText; falls back
        // to a prettified internal name if the reflected call yields nothing.
        std::unordered_map<std::wstring, std::wstring> m_pal_display;
        bool m_pal_display_built = false;
        std::unordered_set<std::wstring> m_pal_named;   // ids the game has a name for (a real species)
        // Backs the const wchar_t* of the launcher / Apply / Cancel labels for the build's
        // lifetime (like m_pal_row_labels does for the species rows).
        std::wstring m_menu_launch_label = L"Configure";
        // The tracked-Pal dot: a bright tehAon-ish magenta, distinct from every other
        // layer colour, icon-less for now (per-species art is the next step).
        static constexpr Engine::FLinearColor_ kPalColor{1.0f, 0.30f, 0.75f, 1.0f};
        static constexpr double kPalDotPx = 22.0;
        // Only mark the nearest few spawns of the tracked Pal, not all ~400: Kenny wants
        // to be guided to the CLOSEST (compass + these markers), and dumping hundreds of
        // extra widgets into the pool destabilised Slate (crashes). The compass still
        // points to the single nearest live.
        static constexpr size_t kPalMaxDots = 15;
        // Dungeon caves: a cave teal, and a nearest-N cap so a dense pocket can't flood the
        // pool. Streaming already limits FindAllOf(PalDungeonEntrance) to nearby, this bounds it.
        static constexpr Engine::FLinearColor_ kDungeonColor{0.35f, 0.85f, 0.75f, 1.0f};
        static constexpr size_t kDungeonMaxDots = 20;
        static constexpr Engine::FLinearColor_ kBossDungeonColor{1.0f, 0.42f, 0.22f, 1.0f};   // boss orange
        // Lucky Pals: gold to match the golden-sparkle VFX; nearest-only ("only need to track
        // nearest", Kenny). kLuckyRangeUU = when the sound/alert fires (300 m); + hysteresis so
        // it fires once per approach, not every tick at the boundary.
        static constexpr Engine::FLinearColor_ kLuckyColor{1.0f, 0.84f, 0.20f, 1.0f};
        // Bright magenta -- no other layer uses it, so the sticky waypoint reads instantly.
        static constexpr Engine::FLinearColor_ kWaypointColor{1.0f, 0.15f, 0.90f, 1.0f};
        static constexpr double kLuckyRangeUU = 30000.0;
        static constexpr double kLuckyHystUU = 3000.0;
        struct Dot
        {
            UObject* widget;
            UObject* slot;
            const wchar_t* icon;   // nullptr = plain dot
            bool icon_applied;
            double base_size;
            int layer_id;
            bool base_hidden;   // collected effigy/note: hidden regardless of toggle
            // World position, kept alongside the canvas one. The nearest readout
            // needs true distances in world units; canvas distance would be metres
            // times the projection scale, and the transform allows an axis swap and
            // per-axis scales, so there is no single divisor that recovers metres.
            double wx, wy;
            // The layer's colour, kept per-dot because a glyph icon is tinted with
            // it. It cannot be looked up from layer_id: effigies/notes/eggs use ids
            // 1000..1002, which are not kLayers indices.
            Engine::FLinearColor_ color{};
            // A note's amber "map pin" disc, drawn UNDER its icon at the same spot (see
            // place_collectables). Not a marker of its own: compute_nearest and the minimap
            // skip it. It used to win the nearest tie (emitted first, same distance), so the
            // compass showed a plain amber circle for the nearest note (Kenny 2026-11-26).
            bool backing = false;
        };
        static constexpr int kWorldItemSlots = 30;      // in-world item icons built
        static constexpr int kWorldItemPerLayer = 5;    // of one layer at once
        std::vector<Dot> m_dots;                           // pooled dot widgets
        std::unordered_map<int, bool> m_layer_on;          // toggle state per layer id

        // interface panel (P2): screen-fixed rows with native checkboxes
        UObject* m_panel_canvas = nullptr;
        int32_t m_panel_canvas_idx = -1;   // its object-array slot: see panel_live()
        // The config modal's centred card canvas (a child of m_panel_canvas, rebuilt every
        // layout while the menu is open; null when closed). Its children are card-relative.
        UObject* m_card_canvas = nullptr;
        UObject* m_card_slot = nullptr;
        std::wstring m_panel_root_name;
        // Map-base flicker hold (screen_canvas, crash 2026-10-18).
        std::chrono::steady_clock::time_point m_stored_seen_visible{};   // last tick our base was on screen
        std::chrono::steady_clock::time_point m_swap_since{};            // when the current swap was first seen
        bool m_swap_pending = false;
        struct PanelRow
        {
            UObject* checkbox;
            int layer_id;
            bool last_checked;
            UObject* dist;   // right-hand "340m NE" label; nullptr if it failed to build
            UObject* card = nullptr;   // the row's background card, for in-place recolour
        };
        std::vector<PanelRow> m_panel_rows;
        bool m_panel_first_poll = true;
        // Dynamic header-label widgets ("Effigies: <type>" / "Pal: <name>"), captured at
        // layout so a selection change can retext them WITHOUT a full panel rebuild.
        // Rebuilding the whole panel on every pick churned Slate and crashed the game
        // (Kenny, clicking through effigy types); update_selection_visuals recolours the
        // affected cards + retexts these in place instead.
        UObject* m_relic_name_lbl = nullptr;
        UObject* m_pal_name_lbl = nullptr;

        // Minimap (#26) SPIKE. Always-on HUD widget parented to WBP_PlayerUI's
        // CanvasPanel_Root. Keyed on that root's full name like the panel, so a
        // rebuilt HUD (respawn, reload) rebuilds the minimap instead of orphaning
        // it. Frame-only for now: the transform and dots come after the go/no-go.
        static constexpr double kMinimapDotPx = 14.0;   // big enough for a recognisable icon
        static constexpr double kMinimapBackPx = 18.0;  // dark disc behind an icon dot
        static constexpr size_t kMinimapMaxDots = 260;
        UObject* m_minimap_canvas = nullptr;
        int32_t m_minimap_canvas_idx = -1;   // object-array slot captured at build, for slot_live()
        std::wstring m_minimap_root_name;
        bool m_minimap_logged = false;
        UObject* m_minimap_frame = nullptr;          // gold border frame behind the bg
        UObject* m_minimap_bg = nullptr;             // background image (holds the terrain render target)
        UObject* m_minimap_you = nullptr;            // centre heading arrow, rotates to yaw
        UObject* m_terrain_rt = nullptr;             // UTextureRenderTarget2D (top-down capture)
        UObject* m_terrain_actor = nullptr;          // ASceneCapture2D following the player
        UObject* m_terrain_comp = nullptr;           // its USceneCaptureComponent2D
        UObject* m_captured_material = nullptr;      // vanilla M_CapturedMaterial, wraps the RT (pinned)
        bool m_terrain_tried = false;                // init attempted (once, or after a failure)
        // Object-array slots of the three capture objects, captured at init, so every
        // later touch can be gated on slot_live(). An every-frame capture whose render
        // target was collected sends the render thread a null resource: the 0x8c crash
        // on entering the world (RenderThread 0, SceneCaptureRendering CaptureCommand).
        int32_t m_terrain_rt_idx = -1;
        int32_t m_terrain_actor_idx = -1;
        int32_t m_terrain_comp_idx = -1;
        // Earliest moment init_terrain may spawn: pushed out whenever the capture is
        // dropped, so a world that has just come up settles before we spawn into it.
        std::chrono::steady_clock::time_point m_terrain_ready_at{};
        bool m_terrain_rewire = false;               // HUD rebuilt around a live capture: re-show its RT
        bool m_terrain_offthread_logged = false;     // one-shot: terrain skipped on the update thread
        std::atomic<DWORD> m_game_tid{0};            // the EngineTick hook's thread (the game thread)
        double m_terrain_ortho = 0.0;                // last OrthoWidth pushed (to react to zoom)
        int m_terrain_rot_log = 0;                    // one-shot: log the capture's actual look direction
        bool m_you_arrowed = false;                  // arrow texture applied yet?
        std::vector<UObject*> m_minimap_dots;        // pooled layer dots on the minimap
        std::vector<UObject*> m_minimap_dot_slots;   // their canvas slots (for repositioning)
        std::vector<const wchar_t*> m_minimap_dot_icon;   // icon each pooled dot currently shows
        std::vector<Engine::FLinearColor_> m_minimap_dot_col;   // ...and the tint it was given
        // A dark disc behind every ICON dot (same index as m_minimap_dots, added to the canvas
        // just before it so it draws underneath): icons sat straight on the terrain capture
        // and washed out on bright ground (Kenny: "icons don't show well on the minimap").
        std::vector<UObject*> m_minimap_backs;
        std::vector<UObject*> m_minimap_back_slots;
        // m_minimap_dot_icon value for a dot that has never been styled (see tick_minimap).
        static constexpr const wchar_t* kUnstyledIcon = L"<unstyled>";
        static auto same_color(const Engine::FLinearColor_& a, const Engine::FLinearColor_& b) -> bool
        {
            return a.R == b.R && a.G == b.G && a.B == b.B && a.A == b.A;
        }
        std::chrono::steady_clock::time_point m_next_minimap{};
        // Set from keydown callbacks (input thread); consumed on the game thread in
        // tick(). Never mutate the g_minimap_* state off-thread -- just request.
        std::atomic<bool> m_minimap_toggle_req{false};   // F8
        std::atomic<int> m_minimap_zoom_req{0};          // F9 in (-1) / F10 out (+1), accumulates
        std::atomic<bool> m_minimap_rotate_req{false};   // F6 rotate/north-up toggle
        bool m_minimap_fast = false;   // true once the per-frame EngineTick drives the minimap
        std::chrono::steady_clock::time_point m_next_mm_frame{};   // ~30 Hz gate for the EngineTick driver
        // Heartbeat: last time the per-frame EngineTick hook actually ran. On a server the
        // hook fires during the startup/menu tick then goes silent once the world is live,
        // which froze the compass empty (it is the hook's only driver). on_update watches
        // this and re-drives the compass at ~3 Hz when the hook stalls. Written on the game
        // thread, read on the update thread: steady_clock ticks in an atomic.
        std::atomic<long long> m_last_frame_hook{0};
        auto stamp_frame_hook() -> void
        {
            m_last_frame_hook.store(std::chrono::steady_clock::now().time_since_epoch().count(),
                                    std::memory_order_relaxed);
        }
        // ONE lock over all of Lodestone's own state (dot pool, nearest set, panel, HUD
        // caches, settings), shared by its two drivers: the game thread's per-frame HUD
        // driver (minimap_frame) and the update thread's 300 ms map tick (tick_map). They
        // used to run concurrently with no lock at all -- the update thread rebuilt
        // m_nearest and grew m_dots while the game thread iterated both, and on a stalled
        // heartbeat both ran the compass at once. Rules that keep it safe:
        //   - the game thread only TRY-locks and skips the frame if the map tick holds it,
        //     so it can never stall the game;
        //   - it is taken OUTSIDE every __try function: the build is /EHsc, so an access
        //     violation swallowed by an SEH guard does not run destructors, and a lock_guard
        //     inside that frame would stay locked for good;
        //   - object-array walks run BEFORE it (tick_walks_seh), never under it.
        // Lock order: m_state_mx, then m_live_mx. Nothing takes m_state_mx while holding
        // m_live_mx.
        std::mutex m_state_mx;
        // SEH tripwire: counts access violations the tick_map guard swallowed. Silent in
        // the normal case; if a future teardown race faults, this surfaces it in the log
        // (from the C++ layer, since the __except scope may not hold C++ objects).
        std::atomic<unsigned> m_seh_hits{0};   // atomics: the game-thread map driver and the
        std::atomic<bool> m_seh_new{false};    // update thread's walks both report here
        // Toggle debounce (server crash from smash-clicking a dense layer). A single
        // toggle of a dense layer (~700 Chest dots) is fine -- the staged reveal budgets
        // it -- but a BURST of on/off clicks generated a storm of visibility/re-place
        // churn that Slate could not survive on a server (render-thread crash; on_update
        // completed every tick). Coalesce: accumulate the changed layers and apply once,
        // ~200 ms after the LAST click. Category folds route through the same settle.
        std::vector<int> m_pending_layers;
        bool m_apply_pending = false;
        std::chrono::steady_clock::time_point m_apply_at{};
        std::chrono::steady_clock::time_point m_next_hud_scan{};   // build_minimap's own rebuild-check gate
        // Shared HUD root, resolved by ONE throttled find_player_hud (a full object-array
        // walk) that both the minimap and compass reuse each frame -- they used to walk
        // it separately, doubling the periodic hitch. Nulled on teardown to force a fresh
        // walk. See hud_root().
        UObject* m_hud_root = nullptr;
        int32_t m_hud_root_idx = -1;   // object-array slot of the cached HUD root, for slot_live()
        UObject* m_hud_owner = nullptr;   // the WBP_PlayerUI that owns m_hud_root
        int32_t m_hud_owner_idx = -1;
        bool m_map_shown = false;   // tick_map saw the world map open (the HUD hides behind it)
        std::chrono::steady_clock::time_point m_next_hud_walk{};
        // Idle-skip: the last pose we actually drew the minimap for; skip the per-frame
        // arrow/dot work (and its Slate invalidation) while the player holds still.
        double m_mm_last_px = 0, m_mm_last_py = 0, m_mm_last_yaw = 0;
        bool m_mm_have_last = false;
        // Auto-zoom: instantaneous player speed (uu/s, EMA-smoothed) -- the pawn's true
        // GetVelocity when available, else a frame-to-frame position delta -- and the
        // smoothed range multiplier eased toward the speed-derived target so zoom in/out
        // glides instead of snapping. The px/py/t below back the position-delta fallback.
        double m_mm_speed_px = 0, m_mm_speed_py = 0;   // last speed sample
        std::chrono::steady_clock::time_point m_mm_speed_t{};
        bool m_mm_speed_have = false;
        double m_mm_speed = 0.0;    // smoothed speed, uu/s
        double m_auto_zoom = 1.0;   // smoothed range multiplier (>= 1)
        // Perf instrument: max build_minimap / tick_minimap cost over a ~5 s window.
        long long m_mm_build_max = 0, m_mm_tick_max = 0;
        // Cost summary: the worst single call of each kind in a 5-minute window, logged
        // as ONE line (always on). A hitch is a worst case, not an average, so these are
        // maxima. Frame/live/HUD run on the game thread; the map tick and its find_map
        // run on UE4SS's update thread, hence atomic.
        long long m_perf_frame_max_us = 0;   // whole per-frame HUD driver
        long long m_perf_live_max_us = 0;    // one live-actor scan (refresh_live_nearest)
        long long m_perf_hud_max_us = 0;     // one HUD-root walk (hud_root)
        int m_perf_hud_n = 0;                // ...and how many there were
        long long m_perf_pc_max_us = 0;      // one walk to re-find the player controller
        int m_perf_pc_n = 0;                 // ...and how many there were
        int m_perf_live_kinds = 0;           // which live kinds the worst live scan handled (bit per kind)
        std::atomic<long long> m_perf_tick_max_us{0};       // whole 300 ms map tick
        std::atomic<long long> m_perf_find_map_max_us{0};   // its find_map alone
        std::chrono::steady_clock::time_point m_perf_next_log{};
        std::chrono::steady_clock::time_point m_mm_next_log{};
        std::chrono::steady_clock::time_point m_mm_dbg_at{};   // throttle for the dot-count diag
        // Cached player controller for the minimap -- resolving it is a ~20 ms object-
        // array walk, so it must never be per-frame. Cleared on HUD rebuild.
        UObject* m_mm_pc = nullptr;
        int32_t m_mm_pc_idx = -1;   // its object-array slot: every use goes through live_mm_pc()
        // The cached controller if it is still the object in its slot, else null. Callers
        // used it as world context (catch counts, schematic flags, IsNight, terrain spawn)
        // and K2_GetPawn'd it unchecked; after a world change that was a call through a
        // freed pointer, caught by SEH only when it happened to fault.
        auto live_mm_pc() const -> UObject*
        {
            return slot_live(m_mm_pc, m_mm_pc_idx) ? m_mm_pc : nullptr;
        }
        bool m_mm_pc_logged = false;

        // Compass strip (#24 revival). Own HUD canvas on the same WBP_PlayerUI root as
        // the minimap, but independent (either can be on/off). One pooled marker per
        // enabled layer -- icon + distance label -- placed at its camera-relative
        // bearing. Reuses the minimap's cached-PC pose + the pre-computed m_nearest, so
        // it never walks the object array per frame.
        UObject* m_compass_canvas = nullptr;
        int32_t m_compass_canvas_idx = -1;   // object-array slot captured at build, for slot_live()
        std::wstring m_compass_root_name;
        UObject* m_compass_backing = nullptr;   // dark bar behind the markers
        UObject* m_compass_center = nullptr;    // "straight ahead" tick at centre
        struct CompassMarker
        {
            UObject* icon = nullptr;
            UObject* icon_slot = nullptr;
            UObject* label = nullptr;
            UObject* label_slot = nullptr;
            const wchar_t* cur_icon = nullptr;   // last art applied (skip re-brushing)
            std::wstring cur_text;               // last distance string (skip re-texting)
            bool cur_glyph = false;
            // A fresh UImage paints as a plain WHITE SQUARE until it is given a brush.
            // "No icon yet" and "this layer has no icon" are both cur_icon == nullptr, so
            // without this flag an icon-less layer (lucky, waypoint) was never styled at
            // all -- the white squares on the strip.
            bool styled = false;
            Engine::FLinearColor_ cur_color{};   // last tint applied
            float cur_opacity = 1.0f;            // dimmed while parked off the arc / only a maybe
            int cur_kind = -1;                   // label colour set for this TrackKind (kind_color)
        };
        // Off-arc chrome, made on first use: a « / » chevron at each strip end and the
        // "behind" caption beside the row under it. Shown only while their zone has markers.
        UObject* m_compass_chev_l = nullptr;
        UObject* m_compass_chev_l_slot = nullptr;
        UObject* m_compass_chev_r = nullptr;
        UObject* m_compass_chev_r_slot = nullptr;
        UObject* m_compass_behind_cap = nullptr;
        UObject* m_compass_behind_cap_slot = nullptr;
        // Last state pushed to each chrome widget, so an unchanged frame makes no reflected
        // calls; `failed` stops a canvas that refused the child from orphaning a new
        // TextBlock every tick. Index: 0 = «, 1 = », 2 = "behind".
        struct ChromeState
        {
            bool shown = false;
            bool failed = false;
            float x = -1e9f, y = -1e9f;
        };
        ChromeState m_compass_chrome[3]{};
        // Screen size in Slate units (viewport px / DPI scale), for keeping the off-arc rows
        // on screen. 0 = unknown (query failed) -> rows are placed unclamped, as before.
        double m_vp_w = 0.0, m_vp_h = 0.0;
        std::chrono::steady_clock::time_point m_next_vp_check{};
        std::vector<CompassMarker> m_compass_markers;   // pooled, reused each rebuild
        // layer id -> its OWN marker index. A marker belongs to ONE layer for the HUD's
        // life, so its icon never flips to another layer's art as arc membership / distance
        // order churn while you turn (Kenny's "phantom effigies flashing as various icons").
        std::unordered_map<int, size_t> m_compass_marker_ix;
        std::chrono::steady_clock::time_point m_next_compass_scan{};       // HUD FindAllOf throttle
        std::chrono::steady_clock::time_point m_next_compass_recompute{};  // nearest-per-layer throttle
        std::chrono::steady_clock::time_point m_next_compass_dbg{};        // rate-limit the why-empty log
        std::atomic<bool> m_compass_toggle_req{false};   // F7
        std::atomic<bool> m_f4_req{false};               // F4 -- save the way in (no focus + Debug=1: census)
        std::atomic<bool> m_menu_toggle_req{false};      // F5 -- toggle the config popup (map-only)
        std::atomic<bool> m_focus_req{false};            // F3 -- focus on what you point at / stop

        // P2: the nearest node of each layer to the player, recomputed per map open.
        // Keyed by layer id (kLayers index, or the 1000+ ids of the extra layers).
        struct Nearest
        {
            double dist_uu{};
            double bearing_deg{};   // 0 = map-north, 90 = map-east (canvas space, for the panel readout)
            // The winning node's world position + art, so the compass strip can place
            // it at a CAMERA-relative bearing (world frame, no map projection) with the
            // right item icon. The canvas bearing_deg above is map-aligned and cannot do
            // camera-relative; these can.
            double wx{}, wy{};
            const wchar_t* icon{nullptr};
            Engine::FLinearColor_ color{};
            double wz{};          // world height, when known (in-world marker)
            bool has_z{false};
        };
        std::unordered_map<int, Nearest> m_nearest;
        // Live nearest-of-each for the actor-based compass layers (eggs/dungeons/lucky),
        // refreshed by refresh_live_nearest off its OWN FindAllOf (not the map-open pool), so the
        // compass tracks things that spawn/stream while walking WITHOUT a map open. Injected into
        // m_nearest after compute_nearest each 1 Hz.
        struct LiveNearest
        {
            double wx = 0.0, wy = 0.0, dist = 0.0;
            bool valid = false;
            double wz = 0.0;
            bool has_z = false;
        };
        std::unordered_map<int, LiveNearest> m_live_nearest;
        // ---- Track-one-Pal, live (Kenny 11-27: "I see all the markers but never see
        // mimogs") -- a marked spawn area rolls Mimog only ~3% of the time. So: point at a
        // real one when the character scan sees it, and once you reach a marked point with
        // none there, hide it for kTrackForget (the area re-rolls later) so the next one
        // takes over. Game thread (or the fallback driver under the state lock) only.
        struct TrackPt
        {
            double x, y, z;
        };
        std::vector<TrackPt> m_track_pts;   // every kept spawn point (place_tracked_pal)
        std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> m_track_cleared;
        // Points hidden because another Pal from the same area's list is standing there
        // (Kenny 11-29: "I see something spawned there so I know immediately it's not a
        // mimog spawn"), and which one. A subset of m_track_cleared. See apply_tells.
        std::unordered_map<uint64_t, std::wstring> m_track_told;
        std::wstring m_cleared_pal;   // species m_track_cleared / m_track_told belong to
        // Every surface spawn point in the world and every species each area can spawn:
        // fixed tables, read once. Per tracked Pal: the areas whose points are marked, with
        // the species that can come WITH it (so seeing one says nothing).
        std::vector<SpawnTell::Point> m_spawn_pts;
        std::unordered_map<uint32_t, std::unordered_set<std::wstring>> m_area_species;
        std::unordered_map<uint32_t, std::unordered_set<std::wstring>> m_track_areas;
        std::unordered_set<std::wstring> m_tell_species;   // any species that can be a tell
        size_t m_tell_seen = 0, m_tell_matched = 0, m_tell_unclear = 0;   // since the last log line
        std::chrono::steady_clock::time_point m_next_tell_log{};
        // Hidden points are about ONE species: start over when another is tracked.
        auto reset_cleared_if_retargeted() -> void
        {
            if (m_cleared_pal != g_track_pal)
            {
                m_cleared_pal = g_track_pal;
                m_track_cleared.clear();
                m_track_told.clear();
                m_track_reach.clear();
            }
        }
        // What the tracked-Pal target is. A real Pal always beats a possible spawn point,
        // however far away it is (Kenny 11-29): seen now, else seen lately, else a point.
        enum TrackKind : int
        {
            TrackSpawn,
            TrackRemembered,
            TrackLive
        };
        TrackKind m_track_kind = TrackSpawn;
        // Every real one we know of. One that leaves the scan (flown past, out of the
        // server's sync range) is remembered where it was last seen, until it is caught or
        // dead, we are close enough to see it is gone, or kTrackRemember runs out. `actor`
        // is only ever compared, never dereferenced.
        struct TrackSight
        {
            UObject* actor;
            double x, y, z;
            std::chrono::steady_clock::time_point last_seen;
            bool live = true;
            std::chrono::steady_clock::time_point near_since{};   // missing while we are this close
        };
        struct TrackHit
        {
            UObject* actor;
            double x, y, z;
        };
        std::vector<TrackSight> m_sights;
        std::wstring m_sight_pal;       // species m_sights belongs to
        int32_t m_sight_count = -1;     // its capture count last time (-1 = no baseline yet)
        std::vector<std::chrono::steady_clock::time_point> m_sight_dropped;   // see update_sights
        std::chrono::steady_clock::time_point m_no_player_since{};
        static constexpr auto kTrackRemember = std::chrono::minutes(3);
        static constexpr double kTrackSameUU = 5000.0;   // back in the scan this close = the same one
        static constexpr double kTrackReachUU = 5000.0;      // 50 m: "you got there"
        static constexpr double kTrackOccupiedUU = 15000.0;  // a live one this close keeps the point
        static constexpr auto kTrackForget = std::chrono::minutes(10);
        // How long to be within reach of a point before "none there" counts: its Pals still
        // have to spawn and replicate, and a fast mount gets there before they do. Only a
        // walk STARTED after this can hide the point. 1.5 s is a first guess; the SPOTTED
        // log line says when a point was hidden too soon.
        static constexpr auto kTrackSettle = std::chrono::milliseconds(1500);
        static constexpr auto kTrackWalk = std::chrono::milliseconds(1000);   // Pal walk while tracking
        struct TrackReach
        {
            std::chrono::steady_clock::time_point since;   // when we came within reach
            bool asked = false;                            // prompt walk already requested
        };
        std::unordered_map<uint64_t, TrackReach> m_track_reach;   // points within reach, not hidden
        static auto track_key(double x, double y) -> uint64_t
        {
            return (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(std::lround(x)))) << 32) |
                   static_cast<uint32_t>(static_cast<int32_t>(std::lround(y)));
        }
        auto track_cleared(double x, double y, std::chrono::steady_clock::time_point now) -> bool
        {
            auto it = m_track_cleared.find(track_key(x, y));
            if (it == m_track_cleared.end())
            {
                return false;
            }
            if (now - it->second > kTrackForget)
            {
                m_track_told.erase(it->first);
                m_track_cleared.erase(it);
                return false;
            }
            return true;
        }
        // Effigy height by position (kEffigyZ parallels kEffigies; INT32_MIN = unknown).
        std::unordered_map<uint64_t, int32_t> m_effigy_z;
        auto effigy_z(double x, double y, double& out) -> bool
        {
            if (m_effigy_z.empty())
            {
                for (size_t i = 0; i < std::size(Data::kEffigies); ++i)
                {
                    if (Data::kEffigyZ[i] != INT32_MIN)
                    {
                        m_effigy_z[track_key(Data::kEffigies[i].x, Data::kEffigies[i].y)] = Data::kEffigyZ[i];
                    }
                }
            }
            auto it = m_effigy_z.find(track_key(x, y));
            if (it == m_effigy_z.end())
            {
                return false;
            }
            out = it->second;
            return true;
        }   // layer id -> nearest actor
        std::chrono::steady_clock::time_point m_next_live_scan{};
        // Live-actor candidates for refresh_live_nearest. The object-array walk that finds
        // them (scan_live_candidates) runs on UE4SS's update thread; the game thread only
        // reads the result. Each entry carries its object-array slot so the reader can
        // prove the actor is still alive (slot_live) before touching it. Only vector
        // moves and flag flips ever happen under m_live_mx -- never an engine call, so a
        // fault swallowed by the SEH guards can never leave it locked.
        struct LiveCand
        {
            UObject* obj;
            int32_t idx;
        };
        enum LiveKind : int
        {
            kLiveEgg,
            kLiveDungeon,
            kLiveSchematic,
            kLivePal,
            kLiveChest,   // not in the rotation: its own clock, read by tick_chests
            kLiveKinds
        };
        // Treasure chests come and go at fixed spots (Data::kLayers[kChestLayer]). A looted
        // one is removed and respawns later; its icon follows (see tick_chests). Same thread
        // rules as the rest of the HUD state.
        static constexpr int kChestLayer = 12;
        static_assert(std::wstring_view{Data::kLayers[kChestLayer].key} == L"Chest");
        Spots::Tracker m_chests;
        std::vector<LiveCand> m_chest_cands;    // the last published list
        std::chrono::steady_clock::time_point m_chest_list_at{};    // when its walk started; 0 = none yet
        std::unordered_set<int> m_chests_open;  // opened but not removed yet (log only)
        std::wstring m_chest_world;             // WorldSaveDirectoryName they belong to
        bool m_chest_world_check = true;        // the world may have changed: ask before judging
        std::chrono::steady_clock::time_point m_chest_world_until{};
        static constexpr auto kChestWalk = std::chrono::milliseconds(2000);
        static constexpr double kChestMatch = 500.0;     // a chest within 5 m of a spot is that spot's
        static constexpr double kChestMatchZ = 2000.0;   // 20 m: it is set down on the ground below
        // Live actors near the player, per layer, for the in-world markers. Filled by
        // refresh_live_nearest; each is slot-checked again before every use, so one that
        // is gone (egg picked up) loses its marker at once. Game-thread driver only.
        std::unordered_map<int, std::vector<LiveCand>> m_live_items;
        static constexpr double kLiveItemReach = 60000.0;   // 600 m: the player moves between scans
        static auto add_live_item(std::vector<LiveCand>* all, UObject* o, double d2) -> void
        {
            if (all && d2 <= kLiveItemReach * kLiveItemReach)
            {
                all->push_back({o, o->GetInternalIndex()});
            }
        }
        std::unordered_map<uint64_t, double> m_poi_z;   // fast travel / towers / sealed realms, by position
        std::mutex m_live_mx;
        std::vector<LiveCand> m_live_cands[kLiveKinds];   // guarded by m_live_mx
        bool m_live_cands_fresh[kLiveKinds]{};            // guarded by m_live_mx
        bool m_live_cands_walked[kLiveKinds]{};           // guarded by m_live_mx: list came from a walk
        int m_live_walk_idx = 0;                                    // update thread: round-robin kind
        std::chrono::steady_clock::time_point m_next_live_walk{};   // update thread
        std::chrono::steady_clock::time_point m_next_pal_walk{};    // update thread: tracked-Pal clock
        bool m_live_off_sent[kLiveKinds]{};                         // update thread: empty list published
        std::atomic<bool> m_track_want_walk{false};   // game thread: a reached point is ready to judge
        std::chrono::steady_clock::time_point m_next_chest_walk{};   // update thread
        std::atomic<bool> m_chest_want_walk{false};   // game thread: an empty chest spot is ready to judge
        std::chrono::steady_clock::time_point m_chest_walk_at{};   // guarded by m_live_mx: chest walk START
        std::chrono::steady_clock::time_point m_pal_walk_at{};   // guarded by m_live_mx: Pal walk START
        std::atomic<bool> m_live_player_ok{false};   // game thread has a player; gates the walks
        // The controller the game thread last validated, with its object-array slot, for
        // the update thread to use as world context (published_pc checks the slot first).
        // Two atomics, not one pair: a torn read just fails the slot check and is skipped.
        std::atomic<UObject*> m_pc_pub{nullptr};
        std::atomic<int32_t> m_pc_pub_idx{-1};
        // Collected state while the map is closed (refresh_collected_closed, update thread).
        bool m_collected_applied = false;     // m_collected is what the pool shows
        std::unordered_set<std::wstring> m_collected;   // obtained keys, last good read
        bool m_collected_known = false;                 // m_collected has been read at all
        std::chrono::steady_clock::time_point m_next_collected_poll{};
        // Catch layer (game thread). Capture counts come off the local player record; "is
        // this id a Pal at all" comes from the character database, remembered per id.
        std::unordered_map<std::wstring, int32_t> m_capture_count;   // species key -> times caught
        bool m_capture_ok = false;                                   // counts read at least once
        std::chrono::steady_clock::time_point m_next_capture_read{};
        std::unordered_map<std::wstring, bool> m_is_pal;             // CharacterID -> GetIsPal
        std::wstring m_catch_species;                                // target last reported in the log
        bool m_catch_reported = false;                               // first-scan filter report done
        UObject* m_local_pawn = nullptr;   // the player's own character, so trackers can skip it
        std::chrono::steady_clock::time_point m_next_catch_log{};
        // Minimap terrain exposure, eased between its day and night values.
        double m_terrain_ev = 0.0;           // bias currently being eased toward the target
        double m_terrain_ev_applied = 0.0;   // bias last written to the capture
        bool m_terrain_night = false;
        std::chrono::steady_clock::time_point m_next_exposure_tick{};
        std::chrono::steady_clock::time_point m_next_night_check{};
        bool m_lucky_in_range = false;   // lucky range-alert latch (fires once per approach)
        bool m_have_player = false;
        static constexpr double kDistCol = 62.0;      // px reserved for "1.2km SW"
        static constexpr double kPanelMargin = 12.0;  // inset from the screen corner

        // Category folding. A header is a checkbox (checked = open); folding hides
        // its rows and re-lays out the panel, so the height must be recomputed and
        // pushed back onto the canvas slot. Open state persists like layer toggles.
        struct PanelCat
        {
            UObject* checkbox;
            std::wstring key;   // header label; the settings key is "Cat:" + this
            bool last_checked;
        };
        std::vector<PanelCat> m_panel_cats;
        std::unordered_map<std::wstring, bool> m_cat_open;
        UObject* m_panel_slot = nullptr;   // canvas slot: holds the panel's offsets
        bool m_panel_relayout = false;     // set by poll_panel, consumed by tick
        int m_panel_builds = 0;            // >1 means we rebuilt; see build_panel
        bool m_autoload_done = false;      // dev autoload is one-shot; see try_autoload

        // ---------------------------------------------------------- settings
        //
        // Layer toggles persist across sessions. This is the mod's ONLY disk access:
        // one small text file next to its own DLL, holding one "LayerKey=0|1" line
        // per layer. No network, no registry, no process spawn -- see tools/audit.
        //
        // Keyed by layer KEY, not index, so reordering or inserting layers can never
        // silently repoint a saved toggle at the wrong data.
        // The main map's world->canvas fit, kept between sessions in calibration.txt beside
        // settings.txt. The World Tree map borrows it (see project), so a session whose first
        // map open was INSIDE the World Tree had none and drew nothing (Kenny 11-27, 0.3.0:
        // "the map doesn't load at all"). A loaded fit counts as worse than any real one
        // (refine 1e9), so the first main-map open still refits and overwrites it.
        auto calibration_path() const -> std::wstring
        {
            std::wstring p = settings_path();
            const auto slash = p.find_last_of(L"\\/");
            return slash == std::wstring::npos ? std::wstring{} : p.substr(0, slash + 1) + L"calibration.txt";
        }

        auto save_calibration() -> void
        {
            const auto path = calibration_path();
            if (path.empty() || !m_calibration)
            {
                return;
            }
            std::wofstream f(path.c_str(), std::ios::trunc);
            if (!f)
            {
                return;
            }
            f.precision(17);
            const auto& t = m_calibration->transform;
            f << L"1 " << t.ax << L" " << t.bx << L" " << t.cx << L" " << t.ay << L" " << t.by << L" " << t.cy
              << L"\n";
        }

        auto load_calibration() -> void
        {
            const auto path = calibration_path();
            if (path.empty())
            {
                return;
            }
            std::wifstream f(path.c_str());
            int ver = 0;
            Project::Calibration c{};
            auto& t = c.transform;
            if (!f || !(f >> ver >> t.ax >> t.bx >> t.cx >> t.ay >> t.by >> t.cy) || ver != 1)
            {
                return;   // first run: the first main-map open fits and saves it
            }
            for (double v : {t.ax, t.bx, t.cx, t.ay, t.by, t.cy})
            {
                if (v != v || std::abs(v) > 1e9)
                {
                    return;
                }
            }
            c.refine_residual_px = 1e9;   // any real fit replaces it
            m_calibration = c;
            Output::send<LogLevel::Default>(STR("[Lodestone] calibration loaded from last session\n"));
        }

        auto settings_path() const -> std::wstring
        {
            HMODULE self{};
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    reinterpret_cast<LPCWSTR>(&Data::kCoal), &self))
            {
                return L"";
            }
            wchar_t buf[MAX_PATH]{};
            const DWORD n = GetModuleFileNameW(self, buf, MAX_PATH);
            if (n == 0 || n >= MAX_PATH)
            {
                return L"";
            }
            std::wstring path(buf, n);
            auto slash = path.find_last_of(L"\\/");
            if (slash == std::wstring::npos)
            {
                return L"";
            }
            path.resize(slash);   // strip "main.dll", leaving .../Mods/Lodestone/dlls

            // UE4SS loads us from <Mod>/dlls/, but that is an implementation detail --
            // nobody looks for their settings inside a folder called "dlls". Hop up to
            // the mod root when that is where we are.
            const auto tail = path.find_last_of(L"\\/");
            if (tail != std::wstring::npos && path.compare(tail + 1, std::wstring::npos, L"dlls") == 0)
            {
                path.resize(tail);
            }
            return path + L"\\settings.txt";
        }

        auto load_settings() -> void
        {
            const auto path = settings_path();
            if (path.empty())
            {
                return;
            }
            std::wifstream f(path.c_str());
            if (!f)
            {
                return;   // first run: defaults stand
            }
            std::unordered_map<std::wstring, bool> saved;
            std::unordered_map<std::wstring, std::wstring> raw;
            std::wstring line;
            while (std::getline(f, line))
            {
                const auto eq = line.find(L'=');
                if (eq == std::wstring::npos || line.empty() || line[0] == L'#')
                {
                    continue;
                }
                saved[line.substr(0, eq)] = line.substr(eq + 1).find(L'1') != std::wstring::npos;
                raw[line.substr(0, eq)] = line.substr(eq + 1);
            }

            // Dot sizing knobs. Parsed before layers so a bad value can't strand the
            // rest of the file.
            auto num = [&](const wchar_t* key, double& out, double lo, double hi) {
                auto it = raw.find(key);
                if (it == raw.end())
                {
                    return;
                }
                try
                {
                    const double v = std::stod(it->second);
                    if (v >= lo && v <= hi)
                    {
                        out = v;
                    }
                }
                catch (...)
                {
                    // leave the default; a typo in settings.txt must not break startup
                }
            };
            num(L"DotScale", g_dot_scale, 0.05, 20.0);
            num(L"DotGrowth", g_dot_growth, -1.0, 1.0);
            num(L"MinimapX", g_minimap_ox, 0.0, 4000.0);
            num(L"MinimapY", g_minimap_oy, 0.0, 4000.0);
            num(L"MinimapSize", g_minimap_px, 80.0, 600.0);
            double range_m = g_minimap_range_uu / 100.0;   // settings are in metres
            // 40 m floor: keep live-capture pals small. 200 m ceiling matches the F9/F10 clamp
            // so a range that already crept past it (a saved 251 m framed a 6x wider area than
            // PalMiniMap and cost ~48 ms/tick to capture) is pulled back on load.
            num(L"MinimapRange", range_m, 40.0, 200.0);
            g_minimap_range_uu = range_m * 100.0;
            num(L"MinimapAutoZoomMax", g_minimap_autozoom_max, 1.0, 6.0);
            num(L"CompassWidth", g_compass_w, 200.0, 3000.0);
            num(L"CompassHeight", g_compass_h, 24.0, 120.0);
            num(L"CompassArc", g_compass_arc, 20.0, 180.0);
            num(L"CompassBehindArc", g_compass_behind_arc, 0.0, 90.0);
            num(L"CompassYawOffset", g_compass_yaw_offset, -360.0, 360.0);
            num(L"CompassLiveSec", g_compass_live_sec, 1.0, 60.0);
            num(L"MinimapTerrainHeight", g_terrain_height, 1000.0, 200000.0);
            double tsrc = g_terrain_source;
            num(L"MinimapTerrainSource", tsrc, 0.0, 9.0);
            g_terrain_source = static_cast<int>(tsrc);
            // Self-heal a saved BaseColor(7): it renders emissive/UI materials with no albedo,
            // so the world's POI sprites came out as flat BLACK/WHITE BOXES on the minimap.
            // Anyone who tried 7 has it persisted in settings.txt, which would otherwise
            // override the fixed default forever -- force it back to lit FinalColorLDR.
            if (g_terrain_source == 7)
            {
                g_terrain_source = 2;
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] MinimapTerrainSource=7 (BaseColor) renders POI sprites as black boxes; "
                        "using 2 (FinalColorLDR) instead\n"));
            }
            num(L"MinimapTerrainExposure", g_terrain_exposure, -10.0, 10.0);
            num(L"MinimapTerrainBrightness", g_terrain_brightness, 0.05, 4.0);
            num(L"MinimapTerrainNightBoost", g_terrain_night_boost, 0.0, 8.0);
            double catch_below = g_catch_below;
            num(L"CatchBelow", catch_below, 1.0, 99.0);
            g_catch_below = static_cast<int>(catch_below);
            {
                double wm = g_world_marker ? 1.0 : 0.0;
                num(L"WorldMarker", wm, 0.0, 1.0);
                g_world_marker = wm >= 0.5;
                num(L"WorldMarkerRange", g_world_marker_range, 10.0, 5000.0);
                num(L"WorldItemRange", g_world_item_range, 0.0, 1000.0);
                double wi = g_world_item_max;
                num(L"WorldItemMax", wi, 1.0, static_cast<double>(kWorldItemSlots));
                g_world_item_max = static_cast<int>(wi);
                double wa = g_world_arrow_max;
                num(L"WorldArrowMax", wa, 0.0, 16.0);
                g_world_arrow_max = static_cast<int>(wa);
            }
            num(L"CompassX", g_compass_ox, 0.0, 4000.0);
            num(L"CompassY", g_compass_oy, 0.0, 4000.0);
            num(L"MenuButtonSize", g_menu_btn_size, 24.0, 96.0);
            num(L"MenuButtonX", g_menu_btn_x, 0.0, 2000.0);
            num(L"MenuButtonY", g_menu_btn_y, 0.0, 2000.0);
            num(L"WaypointX", g_wp_x, -1.0e7, 1.0e7);
            num(L"WaypointY", g_wp_y, -1.0e7, 1.0e7);
            num(L"WaypointZ", g_wp_z, -1.0e7, 1.0e9);
            num(L"WaypointLayer", g_wp_layer, 0.0, 2000.0);
            if (auto it = saved.find(L"WaypointOn"); it != saved.end())
            {
                g_wp_on = it->second;
            }
            if (auto it = raw.find(L"TrackPal"); it != raw.end())
            {
                std::wstring v = it->second;   // trim trailing CR/space (CRLF files)
                while (!v.empty() && (v.back() == L'\r' || v.back() == L' '))
                {
                    v.pop_back();
                }
                g_track_pal = v;
            }
            if (auto it = raw.find(L"TrackRelic"); it != raw.end())
            {
                try
                {
                    const int t = std::stoi(it->second);   // stops at trailing CR/space
                    g_track_relic = relic_type_placed(t) ? t : -1;   // none to find: show all
                }
                catch (...)
                {
                    g_track_relic = -1;   // "All" on any malformed value
                }
            }
            int applied = 0;
            for (int i = 0; i < static_cast<int>(std::size(Data::kLayers)); ++i)
            {
                auto it = saved.find(Data::kLayers[i].key);
                if (it != saved.end())
                {
                    m_layer_on[i] = it->second;
                    ++applied;
                }
            }
            for (const auto& e : kExtraLayers)
            {
                auto it = saved.find(e.key);
                if (it != saved.end())
                {
                    m_layer_on[e.id] = it->second;
                    ++applied;
                }
            }
            int cats = 0;
            for (const auto& [key, val] : saved)
            {
                if (key.starts_with(L"Cat:"))
                {
                    m_cat_open[key.substr(4)] = val;
                    ++cats;
                }
            }
            if (auto it = raw.find(L"Minimap"); it != raw.end())
            {
                g_minimap = (it->second == L"1");
            }
            if (auto it = raw.find(L"Compass"); it != raw.end())
            {
                g_compass = (it->second == L"1");
            }
            if (auto it = raw.find(L"CompassFlipEast"); it != raw.end())
            {
                g_compass_flip_east = (it->second == L"1");
            }
            if (auto it = raw.find(L"CompassEdges"); it != raw.end())
            {
                g_compass_edges = (it->second == L"1");
            }
            if (auto it = raw.find(L"LuckySound"); it != raw.end())
            {
                g_lucky_sound = (it->second == L"1");
            }
            if (auto it = raw.find(L"SchematicHideFound"); it != raw.end())
            {
                g_schematic_hide_found = (it->second == L"1");
            }
            if (auto it = raw.find(L"CompassAnchor"); it != raw.end() && it->second.size() == 2)
            {
                // Two-letter code: vertical (T/C/B) then horizontal (L/C/R).
                switch (it->second[0])
                {
                case L'T': g_compass_ay = 0.0; break;
                case L'C': g_compass_ay = 0.5; break;
                case L'B': g_compass_ay = 1.0; break;
                }
                switch (it->second[1])
                {
                case L'L': g_compass_ax = 0.0; break;
                case L'C': g_compass_ax = 0.5; break;
                case L'R': g_compass_ax = 1.0; break;
                }
            }
            if (auto it = raw.find(L"MinimapTerrain"); it != raw.end())
            {
                g_minimap_terrain = (it->second == L"1");
            }
            if (auto it = raw.find(L"MinimapRotate"); it != raw.end())
            {
                g_minimap_rotate = (it->second == L"1");
            }
            if (auto it = raw.find(L"MinimapAutoZoom"); it != raw.end())
            {
                g_minimap_autozoom = (it->second == L"1");
            }
            if (auto it = raw.find(L"MinimapAnchor"); it != raw.end() && it->second.size() == 2)
            {
                // Two-letter code: vertical (T/C/B) then horizontal (L/C/R).
                switch (it->second[0])
                {
                case L'T': g_minimap_ay = 0.0; break;
                case L'C': g_minimap_ay = 0.5; break;
                case L'B': g_minimap_ay = 1.0; break;
                }
                switch (it->second[1])
                {
                case L'L': g_minimap_ax = 0.0; break;
                case L'C': g_minimap_ax = 0.5; break;
                case L'R': g_minimap_ax = 1.0; break;
                }
            }
            if (auto it = raw.find(L"Debug"); it != raw.end())
            {
                g_debug = (it->second == L"1");
            }
            // Dev autoload. Read from `raw` (not `saved`) because the value is a save
            // directory name, not a flag -- `saved` would reduce "AF5D9C15..." to
            // whether it happens to contain a '1'.
            if (auto it = raw.find(L"AutoLoadWorld"); it != raw.end() && !it->second.empty())
            {
                g_autoload_world = it->second;
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] DEV: AutoLoadWorld={} -- will load this save from the title\n"),
                    g_autoload_world);
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] settings loaded: {} layers, {} categories, DotScale={} DotGrowth={}\n"),
                applied, cats, g_dot_scale, g_dot_growth);
        }

        auto save_settings() -> void
        {
            const auto path = settings_path();
            if (path.empty())
            {
                return;
            }
            std::wofstream f(path.c_str(), std::ios::trunc);
            if (!f)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] could not write settings\n"));
                return;
            }
            f << L"# Lodestone settings. Delete this file to restore defaults.\n";
            f << L"#\n";
            f << L"# Marker sizing: px = base * DotScale * zoom^DotGrowth\n";
            f << L"#   base is 21px for ore/resource layers, 27px eggs, 30px effigies+notes,\n";
            f << L"#   32px live POIs (fast travel/towers/sealed realms -- their compass art\n";
            f << L"#   carries transparent margin, so it needs a bigger box to match).\n";
            f << L"#   DotScale  0.05..20   overall size multiplier (1.5 = half again bigger)\n";
            f << L"#   DotGrowth -1..1      0 = same size at every zoom (default, recommended)\n";
            f << L"#                        >0 grows as you zoom in, <0 shrinks\n";
            f << L"DotScale=" << g_dot_scale << L"\n";
            f << L"DotGrowth=" << g_dot_growth << L"\n";
            // Write the dev autoload back, or the first checkbox click silently eats
            // it: this file is truncated and rebuilt from a fixed key list, so any key
            // not emitted here does not survive a save.
            if (!g_autoload_world.empty())
            {
                f << L"#\n";
                f << L"# DEV: auto-load this save directory from the title screen.\n";
                f << L"# Delete this line to get the normal title menu back.\n";
                f << L"AutoLoadWorld=" << g_autoload_world << L"\n";
            }
            f << L"#\n";
            f << L"# Debug = 1 writes periodic status lines to UE4SS.log (compass, minimap,\n";
            f << L"# live scans, player position on map open) and enables the F4 spawner\n";
            f << L"# census. Leave 0 unless you are chasing a bug. Restart to apply.\n";
            f << L"Debug=" << (g_debug ? 1 : 0) << L"\n";
            f << L"#\n";
            f << L"# Always-on minimap on the HUD (1 = on). Shows your on-layers as dots\n";
            f << L"# around you, north-up, ~300 m radius. Toggle in-game with F8.\n";
            f << L"Minimap=" << (g_minimap ? 1 : 0) << L"\n";
            f << L"# Minimap position: two letters, vertical then horizontal.\n";
            f << L"#   vertical T/C/B (top/centre/bottom), horizontal L/C/R (left/centre/right)\n";
            f << L"#   e.g. CL = centre-left, BR = bottom-right, CC = dead centre.\n";
            f << L"# MinimapX/Y are px margins from an edge (ignored on a centred axis).\n";
            f << L"# Restart to apply.\n";
            const wchar_t vcode = (g_minimap_ay == 0.0) ? L'T' : (g_minimap_ay == 1.0) ? L'B' : L'C';
            const wchar_t hcode = (g_minimap_ax == 0.0) ? L'L' : (g_minimap_ax == 1.0) ? L'R' : L'C';
            f << L"MinimapAnchor=" << vcode << hcode << L"\n";
            f << L"MinimapX=" << g_minimap_ox << L"\n";
            f << L"MinimapY=" << g_minimap_oy << L"\n";
            f << L"# MinimapSize = square edge in px. MinimapRange = radius in metres\n";
            f << L"# (also F9/F10 zoom in-game). Restart to apply a settings.txt change.\n";
            f << L"MinimapSize=" << g_minimap_px << L"\n";
            f << L"MinimapRange=" << (g_minimap_range_uu / 100.0) << L"\n";
            f << L"# MinimapAutoZoom = widen the minimap while moving (1 = on), easing back\n";
            f << L"# in when you stop, so more of the way ahead is visible while travelling.\n";
            f << L"# It SCALES the F9/F10 base range (never overwrites it). MinimapAutoZoomMax\n";
            f << L"# = how far out at full mount/glider speed (2.5 = 2.5x the base range).\n";
            f << L"MinimapAutoZoom=" << (g_minimap_autozoom ? 1 : 0) << L"\n";
            f << L"MinimapAutoZoomMax=" << g_minimap_autozoom_max << L"\n";
            f << L"# EXPERIMENTAL: live terrain under the minimap via a top-down capture\n";
            f << L"# camera (1 = on). Spawns an actor + renders the scene twice per frame.\n";
            f << L"MinimapTerrain=" << (g_minimap_terrain ? 1 : 0) << L"\n";
            f << L"# Terrain tuning while it is being fixed: MinimapTerrainHeight = capture\n";
            f << L"# camera height in uu; MinimapTerrainSource = ESceneCaptureSource\n";
            f << L"# (2=FinalColorLDR, 0=SceneColorHDR, 7=BaseColor/unlit).\n";
            f << L"MinimapTerrainHeight=" << g_terrain_height << L"\n";
            f << L"MinimapTerrainSource=" << g_terrain_source << L"\n";
            f << L"# MinimapTerrainExposure = manual brightness dial for the lit capture\n";
            f << L"# (source 2), in EV stops: 0 = neutral, positive = brighter, negative =\n";
            f << L"# darker. Tune one value so day + night both read. Ignored by BaseColor (7).\n";
            f << L"MinimapTerrainExposure=" << g_terrain_exposure << L"\n";
            f << L"# MinimapTerrainBrightness = brightness gain for the terrain (0.05..4.0).\n";
            f << L"# 1 = neutral, <1 dims (tame a blown-out midday), >1 brightens (lift a too-\n";
            f << L"# dark albedo). One value covers day AND night on BaseColor (7), which never\n";
            f << L"# changes with the sun. Applied as a colour multiply on the RT image.\n";
            f << L"MinimapTerrainBrightness=" << g_terrain_brightness << L"\n";
            f << L"# MinimapTerrainNightBoost = extra exposure at night, in EV stops, added on\n";
            f << L"# top of MinimapTerrainExposure (2.5 = about 5.7x brighter; 0 = off). Fades\n";
            f << L"# in and out at dusk and dawn. If days look too bright, lower\n";
            f << L"# MinimapTerrainExposure -- it no longer has to cover the night as well.\n";
            f << L"MinimapTerrainNightBoost=" << g_terrain_night_boost << L"\n";
            f << L"# Rotate the map with you (1, player faces up) vs north-up (0). F6 toggles.\n";
            f << L"MinimapRotate=" << (g_minimap_rotate ? 1 : 0) << L"\n";
            f << L"#\n";
            f << L"# Compass strip on the HUD (1 = on). Shows the nearest of each enabled\n";
            f << L"# layer at its camera-relative bearing -- centre = straight ahead -- with\n";
            f << L"# the item icon + distance. Toggle in-game with F7.\n";
            f << L"Compass=" << (g_compass ? 1 : 0) << L"\n";
            f << L"# Compass position: two letters, vertical then horizontal (as MinimapAnchor).\n";
            f << L"#   default TC (top-centre, under vanilla's compass bar).\n";
            const wchar_t cvcode = (g_compass_ay == 0.0) ? L'T' : (g_compass_ay == 1.0) ? L'B' : L'C';
            const wchar_t chcode = (g_compass_ax == 0.0) ? L'L' : (g_compass_ax == 1.0) ? L'R' : L'C';
            f << L"CompassAnchor=" << cvcode << chcode << L"\n";
            f << L"CompassX=" << g_compass_ox << L"\n";
            f << L"CompassY=" << g_compass_oy << L"\n";
            f << L"# CompassWidth/Height = strip size in px. CompassArc = degrees shown each\n";
            f << L"# side of centre (90 = a 180-deg forward view). Restart to apply.\n";
            f << L"CompassWidth=" << g_compass_w << L"\n";
            f << L"CompassHeight=" << g_compass_h << L"\n";
            f << L"CompassArc=" << g_compass_arc << L"\n";
            f << L"# CompassEdges = 1 keeps markers outside the arc on screen: past the strip's\n";
            f << L"# left/right end on the side to turn toward, or in a 'behind' row under\n";
            f << L"# it when within CompassBehindArc degrees of straight back. 0 hides them.\n";
            f << L"CompassEdges=" << (g_compass_edges ? 1 : 0) << L"\n";
            f << L"CompassBehindArc=" << g_compass_behind_arc << L"\n";
            f << L"# CompassYawOffset = degrees added to the heading. If markers point the wrong\n";
            f << L"# way (walking to a centred marker moves you AWAY), set 180; ±90 rotates a\n";
            f << L"# quarter. Default 0. Restart to apply.\n";
            f << L"CompassYawOffset=" << g_compass_yaw_offset << L"\n";
            f << L"# CompassFlipEast = 1 mirrors left/right (fixes a marker that is actually NE\n";
            f << L"# showing at NW, etc). Use this for a MIRROR; CompassYawOffset for a rotation.\n";
            f << L"CompassFlipEast=" << (g_compass_flip_east ? 1 : 0) << L"\n";
            f << L"# LuckySound = 1 alerts when the nearest lucky (rare) wild Pal comes within\n";
            f << L"# ~300m. Interim is a log line; a real in-game sound comes in a follow-up.\n";
            f << L"LuckySound=" << (g_lucky_sound ? 1 : 0) << L"\n";
            f << L"# SchematicHideFound = 1 drops schematic puzzle towers you have already\n";
            f << L"# solved, so the Schematic layer is a 'what's left' list. 0 shows them all.\n";
            f << L"SchematicHideFound=" << (g_schematic_hide_found ? 1 : 0) << L"\n";
            f << L"# CompassLiveSec = how often eggs/dungeons/lucky refresh on the compass WITHOUT\n";
            f << L"# opening the map (seconds). Lower = snappier, higher = less CPU. Default 6.\n";
            f << L"CompassLiveSec=" << g_compass_live_sec << L"\n";
            f << L"#\n";
            f << L"# Config cog button (top-right of the open map). Size in px; X/Y nudge it\n";
            f << L"# in from the top-right corner. F5 also toggles the popup. Restart to apply.\n";
            f << L"MenuButtonSize=" << g_menu_btn_size << L"\n";
            f << L"MenuButtonX=" << g_menu_btn_x << L"\n";
            f << L"MenuButtonY=" << g_menu_btn_y << L"\n";
            f << L"#\n";
            f << L"# Track-one-Pal: the INTERNAL species name to mark on the map (needs the\n";
            f << L"# 'Pal' layer toggled on). Examples: SheepBall=Lamball, PinkCat=Cattiva,\n";
            f << L"# ChickenPal=Chikipi, BlueDragon=Azurmane. Empty = track nothing. Restart\n";
            f << L"# to apply (an in-game picker is coming).\n";
            f << L"TrackPal=" << g_track_pal << L"\n";
            f << L"TrackRelic=" << g_track_relic << L"\n";
            f << L"#\n";
            f << L"# Catch layer ('Pals: under N caught'): the compass and minimap point at the\n";
            f << L"# nearest wild Pal of a species you have caught fewer than CatchBelow of.\n";
            f << L"# Restart to apply.\n";
            f << L"CatchBelow=" << g_catch_below << L"\n";
            f << L"#\n";
            f << L"# In-world marker: an icon on screen right over the tracked Pal (or its nearest\n";
            f << L"# unchecked spawn point), effigies and notes within WorldMarkerRange metres, and\n";
            f << L"# everything else on a layer that is ON within WorldItemRange metres (0 = none).\n";
            f << L"# At most WorldItemMax icons at once (up to " << kWorldItemSlots << L"), nearest first, "
              << kWorldItemPerLayer << L" per layer.\n";
            f << L"WorldMarker=" << (g_world_marker ? 1 : 0) << L"\n";
            f << L"WorldMarkerRange=" << g_world_marker_range << L"\n";
            f << L"WorldItemRange=" << g_world_item_range << L"\n";
            f << L"WorldItemMax=" << g_world_item_max << L"\n";
            f << L"# Of those, how many may show while out of view (behind you, off to a side), on a\n";
            f << L"# ring around the middle of the screen with an arrow toward them (0 = none, up to 16).\n";
            f << L"WorldArrowMax=" << g_world_arrow_max << L"\n";
            f << L"#\n";
            f << L"# The focused target (F3). On=1 when there is one; X/Y/Z are world coordinates\n";
            f << L"# (Z 1000000000 = height not known) and Layer is the kind of thing it is.\n";
            f << L"WaypointOn=" << (g_wp_on ? 1 : 0) << L"\n";
            f << L"WaypointX=" << std::llround(g_wp_x) << L"\n";   // a double would round to 6 digits
            f << L"WaypointY=" << std::llround(g_wp_y) << L"\n";
            f << L"WaypointZ=" << std::llround(g_wp_z) << L"\n";
            f << L"WaypointLayer=" << std::llround(g_wp_layer) << L"\n";
            f << L"#\n";
            f << L"# Layer toggles.\n";
            for (int i = 0; i < static_cast<int>(std::size(Data::kLayers)); ++i)
            {
                f << Data::kLayers[i].key << L'=' << (is_layer_on(i) ? 1 : 0) << L'\n';
            }
            for (const auto& e : kExtraLayers)
            {
                f << e.key << L'=' << (is_layer_on(e.id) ? 1 : 0) << L'\n';
            }
            f << L"#\n";
            f << L"# Panel categories: 1 = expanded, 0 = folded.\n";
            for (const auto& [key, val] : m_cat_open)
            {
                f << L"Cat:" << key << L'=' << (val ? 1 : 0) << L'\n';
            }
        }

        // default_on no longer gates dot creation, so it means what it says: the
        // out-of-the-box state of each toggle. Saved settings override it.
        auto seed_layer_defaults() -> void
        {
            for (int i = 0; i < static_cast<int>(std::size(Data::kLayers)); ++i)
            {
                m_layer_on[i] = Data::kLayers[i].default_on;
            }
            // Extra layers (1000+) default ON via is_layer_on's "unknown key => true",
            // except the Pal-species layer: it would otherwise dump a whole species'
            // spawns on every map the first time, so seed it OFF (opt-in).
            m_layer_on[kPalSpeciesLayer] = false;
            // The two pickers (PALS, EFFIGIES) get tall when expanded, so default them
            // FOLDED to keep the panel compact -- the header stays visible to expand.
            // A saved Cat: state (loaded below) overrides this.
            m_cat_open[L"PALS"] = false;
            m_cat_open[L"EFFIGIES"] = false;
            load_settings();
            load_calibration();
        }

        auto is_layer_on(int layer_id) const -> bool
        {
            auto it = m_layer_on.find(layer_id);
            return it == m_layer_on.end() ? true : it->second;
        }

        // Points of a kLayers row that are not inside a dungeon (see WorldItems::underground).
        static auto surface_count(int id) -> int
        {
            static const std::vector<int> counts = [] {
                std::vector<int> v;
                for (size_t l = 0; l < std::size(Data::kLayers); ++l)
                {
                    int n = 0;
                    for (size_t i = 0; i < Data::kLayers[l].count; ++i)
                    {
                        n += WorldItems::underground(Data::kLayerZ[l].z[i]) ? 0 : 1;
                    }
                    v.push_back(n);
                }
                return v;
            }();
            return counts[static_cast<size_t>(id)];
        }

        // Total points of a layer, for the palworld.gg-style count badge. Static layers
        // read their embedded count (surface points only); the live layers (eggs / fast travel / towers / sealed
        // realms) have no static data, so count them from the placed dot pool.
        auto layer_count(int id) const -> int
        {
            if (id >= 0 && id < static_cast<int>(std::size(Data::kLayers)))
            {
                // What the map can show; a layer that is all underground keeps its full count.
                const int surface = surface_count(id);
                return surface > 0 ? surface : static_cast<int>(Data::kLayers[id].count);
            }
            if (id == kEffigyLayer)
            {
                return static_cast<int>(std::size(Data::kEffigies));
            }
            if (id == kNoteLayer)
            {
                return static_cast<int>(std::size(Data::kNotes));
            }
            int n = 0;
            for (const auto& d : m_dots)
            {
                if (d.layer_id == id)
                {
                    ++n;
                }
            }
            return n;
        }

        // How many of a layer's items are already obtained/unlocked ("found"), or -1 if the
        // layer has no completion data (ores, chests, towers, ...). Only the three layers with
        // a real in-game "collected" state report it: effigies + notes (obtained flags) and
        // fast travel (per-player unlock). Drives the found/total badge.
        auto layer_found(int id) const -> int
        {
            if (id == kEffigyLayer)
            {
                return m_eff_found;
            }
            if (id == kNoteLayer)
            {
                return m_note_found;
            }
            if (id == kFastTravelLayer)
            {
                return m_ft_found;
            }
            return -1;
        }

        // The denominator for the badge. Fast travel's layer_count is the REMAINING (locked)
        // dot count, so use the scanned total instead; every other layer uses layer_count.
        auto layer_total(int id) const -> int
        {
            if (id == kFastTravelLayer && m_ft_total >= 0)
            {
                return m_ft_total;
            }
            return layer_count(id);
        }

        // Recompute effigy/note "found" from the obtained set. Called on place AND on
        // refresh, so the badge tracks collection without a full re-place. have=false =>
        // flags unknown, leave both as -1 (badge falls back to a plain count). Counts the
        // full static set (ignoring any relic-type filter) so the badge reflects overall
        // completion, not the currently-shown subset.
        auto recompute_found(const std::unordered_set<std::wstring>& collected, bool have) -> void
        {
            if (!have)
            {
                m_eff_found = -1;
                m_note_found = -1;
                m_collected_applied = false;   // pool placed without flags: the poll must apply them
                return;
            }
            m_collected = collected;
            m_collected_known = true;
            m_collected_applied = true;
            int ef = 0;
            for (size_t i = 0; i < std::size(Data::kEffigies); ++i)
            {
                if (collected.contains(Collected::guid_key(Data::kEffigies[i].guid)))
                {
                    ++ef;
                }
            }
            int nf = 0;
            for (size_t i = 0; i < std::size(Data::kNotes); ++i)
            {
                if (collected.contains(Collected::fold(Data::kNotes[i].row)))
                {
                    ++nf;
                }
            }
            m_eff_found = ef;
            m_note_found = nf;
        }

        // A panel entry: the title banner, a category header, or a toggle row.
        struct PanelItem
        {
            enum Kind
            {
                Title,
                Header,
                Row
            } kind;
            const wchar_t* label;
            int id;                // layer id (Row only)
            // Swatch (Row only): the legend, left of the checkbox. Shows the
            // layer's item icon; falls back to a colour square for layers that
            // have no icon, and for either if the textures never loaded. The
            // checkbox and label stay uniform gold -- colour belongs here, where
            // it identifies without having to stay readable as UI paint.
            const wchar_t* icon = nullptr;
            float r = 0, g = 0, b = 0;
            // Config-menu redesign (2026-07-19). A Row renders in one of four looks:
            //   Pill   -- a layer toggle (the 2-column palworld.gg pill, unchanged).
            //   Pick   -- a full-width menu item (Pal species / effigy type): flat, one
            //             per line so real names never clip; `selected` drives the
            //             highlight, NOT is_layer_on (which defaulted every picker row to
            //             "on" -> the "all highlighted" bug Kenny reported).
            //   Chip   -- a small fixed-width item that wraps into a rail (the A-Z letter
            //             filter); `selected` = the active filter.
            //   Button -- a prominent action (Configure / Apply / Cancel).
            enum Style
            {
                Pill,
                Pick,
                Chip,
                Button,
                Tab     // a top-of-modal tab header (Layers / Effigies / Pals)
            } style = Pill;
            bool selected = false;   // Pick/Chip/Button/Tab: draw the active/highlight state
            // A wide Pill spans the full card width instead of joining the 2-column grid
            // (the effigy / pal layer-toggle summary rows, which sit above their picks).
            bool wide = false;
            // Inert: drawn dimmed and its click does nothing (the page-info line, Prev on the
            // first page, Next on the last), so a dead control does not look live.
            bool inert = false;
        };

        // A toggle row for a kLayers entry, carrying what its swatch needs.
        auto layer_row(int idx) -> PanelItem
        {
            const auto& l = Data::kLayers[idx];
            // Show the real in-game item name (l.display), not the internal key -- the key
            // stays the settings.txt id + log label everywhere else.
            // A layer with nothing on the surface has no map pins: say where its items are,
            // or the toggle looks broken.
            static const std::vector<std::wstring> dungeon_labels = [] {
                std::vector<std::wstring> v;
                for (const auto& row : Data::kLayers)
                {
                    v.push_back(std::wstring(row.display) + L" (dungeon)");
                }
                return v;
            }();
            const wchar_t* label =
                surface_count(idx) == 0 ? dungeon_labels[static_cast<size_t>(idx)].c_str() : l.display;
            return {PanelItem::Row, label, idx, l.icon, Style::srgb8(l.r), Style::srgb8(l.g), Style::srgb8(l.b)};
        }

        // The panel model. Two modes (2026-07-19 redesign):
        //   CLOSED -- a single launcher Button. The map shows only the last-applied set;
        //             nothing here can change it until the menu is opened.
        //   OPEN   -- the config menu. Layer toggles / Pal / effigy are edited in STAGED
        //             copies; Apply commits them to the map in one budgeted pass, Cancel
        //             discards. Picker rows are flat menu items (Pick/Chip), NOT toggle
        //             pills, so they no longer all read as "on".
        auto panel_items() -> std::vector<PanelItem>
        {
            std::vector<PanelItem> v;
            if (!m_menu_open)
            {
                v.push_back({PanelItem::Title, L"Lodestone " LODESTONE_VERSION, 0});
                v.push_back({PanelItem::Row, L"Configure map", kMenuOpen, nullptr, 0.0f, 0.0f, 0.0f,
                             PanelItem::Button, false});
                return v;
            }

            // Open = the tabbed config modal. Title + tab bar, then ONLY the active tab's
            // body; Apply / Cancel go at the very bottom (appended after this switch).
            v.push_back({PanelItem::Title, L"Configure Lodestone " LODESTONE_VERSION, 0});
            {
                static const wchar_t* const kTabName[3] = {L"Layers", L"Effigies", L"Pals"};
                for (int t = 0; t < 3; ++t)
                {
                    v.push_back({PanelItem::Row, kTabName[t], kTabBase + t, nullptr, 0.0f, 0.0f, 0.0f,
                                 PanelItem::Tab, m_active_tab == t});
                }
            }

            if (m_active_tab == 0)   // LAYERS tab: the on/off toggles, grouped
            {
                v.push_back({PanelItem::Header, L"COLLECTABLES", 0});
                v.push_back({PanelItem::Row, L"Notes", kNoteLayer, Data::kNoteIcon, 0.90f, 0.02f, 0.45f});
                v.push_back({PanelItem::Row, L"Eggs (nearby)", kEggLayer, Data::kEggIcon, 1.0f, 0.82f, 0.15f});

                v.push_back({PanelItem::Header, L"ORES", 0});
                for (int idx : {0, 1, 2, 3, 4, 6, 7, 8, 9, 18, 22, 24})   // Coal..NightStone + Paldium
                {                                                           // + OreRocks + Chromite
                    v.push_back(layer_row(idx));
                }

                v.push_back({PanelItem::Header, L"RESOURCES", 0});
                for (int idx : {5, 10, 11, 15, 16, 19, 20, 21, 23})   // Oil, DogCoin, Lotus, FruitTree, CaveMushroom,
                {                                                     // RedBerry, Mushroom, SkillFruit, AncientBark
                    v.push_back(layer_row(idx));
                }

                v.push_back({PanelItem::Header, L"POINTS OF INTEREST", 0});
                for (int idx : {12, 14, 13, 17, 25, 26, 27, 28})   // Chest, Outpost, Junk, Boss, CaveSite,
                                                                   // TreasureMap, MapTower, Npc
                {
                    v.push_back(layer_row(idx));
                }
                // Live layers: read from the game's own location points, no embedded data.
                // Vanilla already draws the fast-travel points you HAVE found, so this layer
                // only adds the ones you have not (see place_live_pois).
                v.push_back({PanelItem::Row, L"Fast Travel", kFastTravelLayer, kFastTravelIcon, 0.40f, 0.85f, 1.0f});
                v.push_back({PanelItem::Row, L"Syndicate Towers", kTowerLayer, kTowerIcon, 1.0f, 0.45f, 0.85f});
                v.push_back({PanelItem::Row, L"Sealed Realms", kSealedLayer, kSealedIcon, 0.70f, 0.55f, 1.0f});
                v.push_back({PanelItem::Row, L"Dungeons", kDungeonLayer, kDungeonIcon, 0.35f, 0.85f, 0.75f});
                v.push_back({PanelItem::Row, L"Boss Dungeons", kBossDungeonLayer, kBossDungeonIcon, 1.0f, 0.42f, 0.22f});
                v.push_back({PanelItem::Row, L"Schematics", kSchematicLayer, kSchematicIcon, 0.35f, 0.80f, 1.0f});
                v.push_back({PanelItem::Row, L"Lucky Pals", kLuckyLayer, kLuckyIcon, 1.0f, 0.84f, 0.20f});
                m_catch_label = L"Pals: under " + std::to_wstring(g_catch_below) + L" caught";
                v.push_back({PanelItem::Row, m_catch_label.c_str(), kCatchLayer, kCatchIcon, 0.45f, 0.85f, 1.0f});
                v.push_back({PanelItem::Row, L"Hunting grounds", kHuntLayer, kHuntIcon, 1.0f, 0.62f, 0.20f});
            }
            else if (m_active_tab == 1)   // EFFIGIES tab: on/off summary + a type radio
            {
                m_relic_label = (m_stage_relic < 0)
                                    ? std::wstring(L"Lifmunk Effigy: All")
                                    : (L"Lifmunk Effigy: " + std::wstring(Data::kRelicTypeName[m_stage_relic]));
                {
                    const wchar_t* sum_icon =
                        (m_stage_relic >= 0 && m_stage_relic < Data::kRelicTypeCount)
                            ? Data::kRelicTypeIcon[m_stage_relic]
                            : Data::kEffigyIcon;
                    PanelItem relic_sum{PanelItem::Row, m_relic_label.c_str(), kEffigyLayer, sum_icon,
                                        0.35f, 1.0f, 0.20f};
                    relic_sum.wide = true;   // full-width toggle above the radio
                    v.push_back(relic_sum);
                }
                v.push_back({PanelItem::Header, L"Show which type", 0});
                v.push_back({PanelItem::Row, L"All types", kRelicAll, Data::kEffigyIcon, 0.0f, 0.0f, 0.0f,
                             PanelItem::Pick, m_stage_relic < 0});
                for (int t = 0; t < Data::kRelicTypeCount; ++t)
                {
                    if (!relic_type_placed(t))
                    {
                        continue;   // nothing on the map to show
                    }
                    // Each type row shows that relic's own Pal-statue icon.
                    v.push_back({PanelItem::Row, Data::kRelicTypeName[t], kRelicPickBase + t,
                                 Data::kRelicTypeIcon[t], 1.0f, 1.0f, 1.0f, PanelItem::Pick, m_stage_relic == t});
                }
            }
            else   // m_active_tab == 2: PALS tab: on/off summary + A-Z rail + species list
            {
                m_pal_label = m_stage_pal.empty() ? std::wstring(L"Pal: none")
                                                  : (L"Pal: " + display_name(m_stage_pal));
                {
                    PanelItem pal_sum{PanelItem::Row, m_pal_label.c_str(), kPalSpeciesLayer, nullptr, kPalColor.R,
                                      kPalColor.G, kPalColor.B};
                    pal_sum.wide = true;   // full-width toggle above the rail + list
                    v.push_back(pal_sum);
                }
                build_pal_display();   // one-time enumerate + localize (needs the tables loaded)
                m_pal_row_labels.clear();
                if (m_pal_species.empty())
                {
                    m_pal_row_labels.push_back(L"(open map once to load list)");
                    {
                        PanelItem hint{PanelItem::Row, m_pal_row_labels.back().c_str(), kLetterAll, nullptr, 0.0f,
                                       0.0f, 0.0f, PanelItem::Pick, false};
                        hint.wide = true;   // a full-width hint line, not a half-grid cell
                        v.push_back(hint);
                    }
                }
                else
                {
                    static const wchar_t* const kAZ[26] = {
                        L"A", L"B", L"C", L"D", L"E", L"F", L"G", L"H", L"I", L"J", L"K", L"L", L"M",
                        L"N", L"O", L"P", L"Q", L"R", L"S", L"T", L"U", L"V", L"W", L"X", L"Y", L"Z"};
                    // The PanelItems hold const wchar_t* into m_pal_row_labels, so reserve the
                    // whole block before the first push (a realloc mid-fill would dangle every
                    // earlier pointer): search line + one page + the page-info line.
                    m_pal_row_labels.reserve(kPalListMax + 3);
                    // Search line, always first. Tapping letters on the rail below builds an
                    // on-screen search across ALL species; tapping this line clears it.
                    std::wstring shown_query = m_pal_query;
                    for (auto& ch : shown_query)
                    {
                        ch = static_cast<wchar_t>(std::towupper(ch));
                    }
                    m_pal_row_labels.push_back(
                        m_pal_query.empty() ? std::wstring(L"Tap letters to search all Pals, or All for the full list")
                                            : (L"Search: " + shown_query + L"_     (tap here to clear)"));
                    {
                        PanelItem line{PanelItem::Row, m_pal_row_labels.back().c_str(), kLetterAll, nullptr, 0.0f,
                                       0.0f, 0.0f, PanelItem::Pick, !m_pal_query.empty()};
                        line.wide = true;
                        v.push_back(line);
                    }
                    {
                        // Letter rail. Before the first tap: only letters some name STARTS
                        // with. While searching: every letter (any can narrow "la" -> "lam"),
                        // plus "Del" to take the last one back. "All" lists every species.
                        bool has[26] = {};
                        for (const auto& s : m_pal_species)
                        {
                            const std::wstring disp = display_name(s);
                            wchar_t c = disp.empty() ? L'?' : disp[0];
                            if (c >= L'a' && c <= L'z')
                            {
                                c = static_cast<wchar_t>(c - 32);
                            }
                            if (c >= L'A' && c <= L'Z')
                            {
                                has[c - L'A'] = true;
                            }
                        }
                        for (int i = 0; i < 26; ++i)
                        {
                            if (!has[i] && m_pal_query.empty())
                            {
                                continue;
                            }
                            // Highlight the letter tapped last (with one letter, that is the
                            // starts-with filter -- the old rail's active letter).
                            const bool sel = !m_pal_query.empty() &&
                                             m_pal_query.back() == static_cast<wchar_t>(L'a' + i);
                            v.push_back({PanelItem::Row, kAZ[i], kLetterBase + i, nullptr, 0.0f, 0.0f, 0.0f,
                                         PanelItem::Chip, sel});
                        }
                        if (!m_pal_query.empty())
                        {
                            v.push_back({PanelItem::Row, L"Del", kPalBackspace, nullptr, 0.0f, 0.0f, 0.0f,
                                         PanelItem::Chip, false});
                        }
                        v.push_back({PanelItem::Row, L"All", kPalShowAll, nullptr, 0.0f, 0.0f, 0.0f, PanelItem::Chip,
                                     m_pal_query.empty() && m_pal_filter == L"*"});
                    }
                    if (!m_pal_query.empty() || !m_pal_filter.empty())
                    {
                        // One PAGE of the matching species, REAL names, staged selection
                        // highlighted. Paged rather than capped, so every species is reachable
                        // while the layout stays under the 262-row crash. A row's id is its
                        // index in the WHOLE filtered list, so handle_pal_pick maps it back
                        // whatever page it was on.
                        const auto list = filtered_species();
                        const size_t pages = list.empty() ? 1 : (list.size() + kPalListMax - 1) / kPalListMax;
                        if (m_pal_page >= pages)
                        {
                            m_pal_page = pages - 1;
                        }
                        const size_t first = m_pal_page * kPalListMax;
                        const size_t last = std::min(list.size(), first + kPalListMax);
                        for (size_t i = first; i < last; ++i)
                        {
                            m_pal_row_labels.push_back(display_name(list[i]));
                            v.push_back({PanelItem::Row, m_pal_row_labels.back().c_str(),
                                         kPalPickBase + static_cast<int>(i), nullptr, 0.0f, 0.0f, 0.0f,
                                         PanelItem::Pick, list[i] == m_stage_pal});
                        }
                        if (list.empty() || pages > 1)
                        {
                            m_pal_row_labels.push_back(
                                list.empty() ? (L"No Pal matches \"" + shown_query + L"\"")
                                             : (L"Page " + std::to_wstring(m_pal_page + 1) + L" of " +
                                                std::to_wstring(pages) + L"  -  " + std::to_wstring(list.size()) +
                                                L" Pals"));
                            PanelItem info{PanelItem::Row, m_pal_row_labels.back().c_str(), kPalPageInfo, nullptr,
                                           0.0f, 0.0f, 0.0f, PanelItem::Pick, false};
                            info.wide = true;
                            info.inert = true;   // full width: also closes the 2-up grid so Prev/Next pair below
                            v.push_back(info);
                        }
                        if (pages > 1)
                        {
                            PanelItem prev{PanelItem::Row, L"< Prev", kPalPrev, nullptr, 0.0f, 0.0f, 0.0f,
                                           PanelItem::Pick, false};
                            prev.inert = m_pal_page == 0;
                            v.push_back(prev);
                            PanelItem next{PanelItem::Row, L"Next >", kPalNext, nullptr, 0.0f, 0.0f, 0.0f,
                                           PanelItem::Pick, false};
                            next.inert = m_pal_page + 1 >= pages;
                            v.push_back(next);
                        }
                        // Diagnostic: the wild-spawner set has ~482 entries and one letter
                        // clustered to ~197. Log the true count so the pollution can be
                        // tracked down (variants? non-pal spawner rows?).
                        Output::send<LogLevel::Default>(STR("[Lodestone] pal list: {} -> {} species, page {}/{}\n"),
                                                        m_pal_query.empty() ? m_pal_filter : m_pal_query, list.size(),
                                                        m_pal_page + 1, pages);
                    }
                }
            }
            // Footer: Cancel + Apply side by side at the card bottom. The blank header above
            // closes any open 2-column grid so the two buttons pair on their own fresh row.
            v.push_back({PanelItem::Header, L"", 0});
            v.push_back({PanelItem::Row, L"Cancel", kMenuCancel, nullptr, 0.0f, 0.0f, 0.0f, PanelItem::Button, false});
            v.push_back({PanelItem::Row, L"Apply", kMenuApply, nullptr, 0.0f, 0.0f, 0.0f, PanelItem::Button, true});
            return v;
        }
        // A collectable dot whose visibility depends on the live obtained set.
        // key = 32-hex instance GUID (effigies) or NoteRowName (notes); both are
        // matched against Collected::gather()'s union of obtained keys.
        struct GuidDot
        {
            size_t dot_index;
            std::wstring key;
        };
        std::vector<GuidDot> m_guid_dots;                  // effigy/note dots for refresh
        // "What's left" completion counts, shown as found/total badges in the panel. -1 =
        // no data yet (flags not gathered / layer not scanned) -> badge shows a plain count.
        // Effigies/notes come from the obtained set; fast travel from the per-player unlock
        // filter in place_live_pois. Other layers have no in-game "collected" concept.
        int m_eff_found = -1;
        int m_note_found = -1;
        int m_ft_found = -1;
        int m_ft_total = -1;
        double m_applied_zoom = 1.0;
        std::optional<Project::Calibration> m_calibration;
        // World Tree (11-27, Kenny's friend): the map screen has TWO bodies -- MainMap and
        // Tree -- each showing its own box of MainWorld_5 (DT_WorldMapUIData
        // landScapeRealPositionMin/Max, pak-decoded below; the live body's
        // Min/MaxLandScapePosition override them when readable). One transform for
        // everything drew the 47 Tree effigies (and Tree ore/chests/bosses) off the
        // main map's top-left edge, and nothing on the Tree map. Now each point goes
        // only to the body whose box holds it (vanilla: GetMapNameByWorldLocation), and
        // the Tree body reuses the main pin fit: both bodies are the same widget at the
        // same texture size, so a point's UV in its own box lands where the same UV
        // would on the main map.
        struct MapBounds
        {
            double min_x, min_y, max_x, max_y;
        };
        static constexpr MapBounds kMainBounds{-1099400.0, -724400.0, 349400.0, 724400.0};
        static constexpr MapBounds kTreeBounds{347351.5, -818197.0, 689148.5, -476400.0};
        MapBounds m_body_bounds[2] = {kMainBounds, kTreeBounds};
        int m_map_kind = 0;            // body we draw on: 0 main, 1 World Tree
        std::wstring m_map_name;       // its MapName, for the change log
        bool m_tree_checked = false;   // Tree pin-vs-prediction check logged for this body
        bool m_tree_nocal_logged = false;

        auto in_tree(double wx, double wy) const -> bool
        {
            const auto& t = m_body_bounds[1];
            return wx >= t.min_x && wx <= t.max_x && wy >= t.min_y && wy <= t.max_y;
        }

        // World -> canvas on the body being drawn; NaN when the point belongs to the
        // other map (every caller already drops NaN). Needs m_calibration.
        auto project(double wx, double wy) const -> Project::Vec2
        {
            const int kind = in_tree(wx, wy) ? 1 : 0;
            if (kind != m_map_kind)
            {
                const double nan = std::nan("");
                return {nan, nan};
            }
            if (kind == 0)
            {
                return m_calibration->transform.apply(wx, wy);
            }
            const auto& m = m_body_bounds[0];
            const auto& t = m_body_bounds[1];
            const double qx = m.min_x + (wx - t.min_x) * (m.max_x - m.min_x) / (t.max_x - t.min_x);
            const double qy = m.min_y + (wy - t.min_y) * (m.max_y - m.min_y) / (t.max_y - t.min_y);
            return m_calibration->transform.apply(qx, qy);
        }
        // The world->canvas transform is a fixed map property, but the runtime pin set is
        // unstable on a server (boss/FT pins drop out some opens). So we KEEP the best
        // calibration across map-body swaps; this flags a re-evaluation on a new body.
        bool m_recheck_cal = false;
        bool m_placed = false;
        bool m_collapsed = true;
        int m_log_budget = 20;
        int m_zoom_log_budget = 12;
        std::wstring m_last_vis_log = L"<unset>";   // log layer visibility on change, not on a budget
        int m_poll_log_budget = 8;
        bool m_logged_poll = false;
        bool m_flag_probe_done = false;

      public:
        Mod()
        {
            ModVersion = LODESTONE_VERSION;
            ModName = STR("Lodestone");
            ModAuthors = STR("tehAon");
            ModDescription = STR("Lodestone: resources, collectables and POIs on the Palworld map");
            Output::send<LogLevel::Default>(STR("[Lodestone] v{} loaded\n"), LODESTONE_VERSION);
        }

        auto on_unreal_init() -> void override
        {
            m_unreal_ready = true;
            // Before any dot is created or any panel row is built: defaults first,
            // then saved settings on top.
            seed_layer_defaults();
            Output::send<LogLevel::Default>(STR("[Lodestone] Unreal initialized\n"));

            // Minimap hotkeys: F8 toggle, F9 zoom in, F10 zoom out. Callbacks run on
            // UE4SS's input thread, so they only set request flags; tick() applies
            // them on the game thread.
            {
                Input::ModifierKeyArray no_mods{};
                no_mods.fill(Input::ModifierKey::MOD_KEY_START_OF_ENUM);
                register_keydown_event(Input::Key::F8, no_mods,
                                       [this]() { m_minimap_toggle_req.store(true); });
                register_keydown_event(Input::Key::F9, no_mods,
                                       [this]() { m_minimap_zoom_req.fetch_sub(1); });   // zoom in
                register_keydown_event(Input::Key::F10, no_mods,
                                       [this]() { m_minimap_zoom_req.fetch_add(1); });   // zoom out
                register_keydown_event(Input::Key::F6, no_mods,
                                       [this]() { m_minimap_rotate_req.store(true); });  // rotate/north-up
                // NOT F11 -- the OS/game grabs F11 as fullscreen and it resized the window
                // (Kenny). F6 is free and keeps the minimap keys grouped (F6-F10).
                register_keydown_event(Input::Key::F7, no_mods,
                                       [this]() { m_compass_toggle_req.store(true); });  // compass strip
                // F4: save where you stand as the way in to the focused target (again in the
                // same spot: remove it). With no focus and Debug=1 it is the old dev census.
                register_keydown_event(Input::Key::F4, no_mods,
                                       [this]() { m_f4_req.store(true); });
                // F5: toggle the config popup while the world map is open. Input thread --
                // only touch the atomic; the game thread acts on it (see tick_map).
                register_keydown_event(Input::Key::F5, no_mods,
                                       [this]() { m_menu_toggle_req.store(true); });
                // F3: focus on what you look at (or the map icon under the mouse), or stop.
                // Input thread -- only touch the atomic.
                register_keydown_event(Input::Key::F3, no_mods,
                                       [this]() { m_focus_req.store(true); });
            }

            // Icons must be loaded on the GAME thread, and none of the mod hooks
            // run there: on_update is UE4SS's own event loop, on_unreal_init is
            // UE4SS-InitThread, on_ui_init is the render thread. UEngine::Tick is
            // the game thread by definition -- UE4SS records GGameThreadId inside
            // its EngineTick hook -- so bounce onto it. This is the same primitive
            // Lua's ExecuteInGameThread is built on; it is not Lua-specific.
            if (!UE4SSRuntime::IsEngineTickAvailable())
            {
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] EngineTick unavailable (AOB scan missed) -- icons stay off, colored dots\n"));
                return;
            }
            Unreal::Hook::RegisterEngineTickPreCallback(
                [this](auto& data, auto*, float, bool) {
                    if (tick_load_icons())
                    {
                        data.RemoveSelf();   // done or given up; stop costing a per-frame call
                    }
                },
                {false, false, STR("Lodestone"), STR("LoadIcons")});

            // Drive the minimap per-frame so the heading arrow, rotation and terrain
            // follow are smooth -- the 300 ms on_update made them steppy. Persistent
            // (never RemoveSelf); tick() only drives the minimap if this never runs.
            Unreal::Hook::RegisterEngineTickPreCallback(
                [this](auto&, auto*, float, bool) {
                    // ~30 Hz: smooth for the arrow/rotation, but keeps the per-frame
                    // find_player_hud (a FindAllOf) and dot work off the render hot path.
                    const auto now = std::chrono::steady_clock::now();
                    if (now < m_next_mm_frame)
                    {
                        return;
                    }
                    m_next_mm_frame = now + std::chrono::milliseconds(33);
                    // EngineTick is the game thread by definition: remember which one it
                    // is, so terrain work can refuse to run anywhere else.
                    m_game_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
                    // Two guard layers (see minimap_frame): C++ catch keeps the hook
                    // alive on a ProcessEvent-not-available throw; SEH inside swallows an
                    // access violation from a freed object during world teardown.
                    minimap_frame();
                    // Map overlay + panel, on this (the game) thread -- see m_find_mx.
                    map_frame();
                },
                {false, false, STR("Lodestone"), STR("Minimap")});
            m_minimap_fast = true;
            // Grace for the first fire: until then the update thread must not decide the
            // game-thread driver is dead and drive the map itself.
            m_last_map_frame.store(std::chrono::steady_clock::now().time_since_epoch().count());

            // Map widget registry (see m_known_mx). Readonly post-hook: never alters the
            // constructed object. FNAME_Add: the blueprint classes may not be loaded yet.
            m_known_fname[0] = FName(STR("WBP_Map_Body_C"), FNAME_Add);
            m_known_fname[1] = FName(STR("WBP_Map_Base_C"), FNAME_Add);
            Unreal::Hook::RegisterStaticConstructObjectPostCallback(
                [this](auto& data, const FStaticConstructObjectParameters&) {
                    on_constructed(data.GetOriginalFunctionCallResult());
                },
                {false, true, STR("Lodestone"), STR("MapWidgets")});
        }

        auto on_update() -> void override
        {
            if (!m_unreal_ready)
            {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - m_last_tick < std::chrono::milliseconds(300))
            {
                return;
            }
            m_last_tick = now;
            tick();
        }

      private:
        auto log_once(const wchar_t* msg) -> void
        {
            if (m_log_budget > 0)
            {
                --m_log_budget;
                Output::send<LogLevel::Default>(STR("[Lodestone] {}\n"), msg);
            }
        }

        // What find_map found, with each widget's object-array slot so the locked half of
        // the tick can prove it is still alive (slot_live) before touching it.
        struct MapFind
        {
            UObject* root = nullptr;
            UObject* body_canvas = nullptr;
            UObject* mask = nullptr;
            int32_t root_idx = -1;
            int32_t body_idx = -1;
            int32_t mask_idx = -1;
            bool open = false;
            int map_kind = 0;          // 0 main, 1 World Tree (see project)
            std::wstring map_name;     // body MapName ("" if unreadable)
            std::wstring screen_map;   // base CurrentDisplayMapName ("" if unreadable)
            MapBounds bounds{};        // body Min/MaxLandScapePosition
            bool have_bounds = false;
            // Every WBP_Map_Base_C instance (live when listed), for screen_canvas: gathered
            // on the update thread so the game thread's panel code never walks.
            std::vector<LiveCand> bases;
        };

        // ---- Threading (2026-11-15) ---------------------------------------------------
        // All map/panel/dot UMG work runs on the GAME thread (map_frame, from the EngineTick
        // hook). It used to run on UE4SS's update thread, and both crashes after the state
        // lock (10-18, 11-09) were the same shape: the update thread migrated + rebuilt the
        // panel, then the game thread faulted ~1 s later with no Lodestone frame -- Slate
        // reading widgets another thread was editing. The update thread keeps every
        // object-array walk and PUBLISHES what it found (m_pub_*); the game thread only
        // touches UMG. If the game-thread driver goes silent (the server EngineTick stall
        // the compass fallback exists for), the update thread drives the map as before.
        //
        // Lock order: m_state_mx, then m_live_mx. m_find_mx and m_known_mx are leaves:
        // nothing else is taken while either is held.
        std::vector<LiveCand> m_frame_bases;   // this tick's MapFind::bases (set by tick_map)
        std::mutex m_find_mx;
        MapFind m_pub_find{};
        uint64_t m_pub_seq = 0;                       // bumped by every publish
        uint64_t m_map_frame_seq = 0;                 // last publish the game thread consumed
        std::chrono::steady_clock::time_point m_next_map_frame{};
        std::atomic<long long> m_last_map_frame{0};   // game-thread map driver heartbeat
        bool m_map_fallback = false;                  // update thread currently drives the map
        std::atomic<long long> m_perf_map_frame_max_us{0};
        // POI point lists walked on the update thread for poi_objects (see there).
        std::vector<LiveCand> m_pub_poi[3];
        std::chrono::steady_clock::time_point m_pub_poi_at[3]{};
        // Map widget registry. A StaticConstructObject post-hook records every new
        // WBP_Map_Body_C / WBP_Map_Base_C, so find_map and screen_canvas read a short list
        // instead of walking the whole object array every 300 ms (find_map alone was
        // 65-110 ms per walk and climbing). A safety walk still runs: every 60 s, or every
        // 10 s while no visible map body is known, and every tick until the hook has fired.
        std::mutex m_known_mx;
        std::vector<LiveCand> m_known[2];             // 0 = map bodies, 1 = map bases
        FName m_known_fname[2]{};
        std::atomic<unsigned long long> m_constructs{0};   // construct-hook liveness
        std::chrono::steady_clock::time_point m_next_safety_walk[2]{};
        auto on_constructed(UObject* o) -> void
        {
            // Hot path: runs for EVERY object the game constructs. No allocation, no
            // reflection -- a class-name FName compare, then a short locked push.
            m_constructs.fetch_add(1, std::memory_order_relaxed);
            if (!o)
            {
                return;
            }
            UClass* c = o->GetClassPrivate();
            if (!c)
            {
                return;
            }
            const FName& n = c->GetNamePrivate();
            const int which = n == m_known_fname[0] ? 0 : n == m_known_fname[1] ? 1 : -1;
            if (which < 0)
            {
                return;
            }
            const int32_t idx = o->GetInternalIndex();
            // Bounded try-lock, never a blocking one: this runs on the game thread, and an
            // SEH-swallowed fault (/EHsc skips destructors) could in theory orphan the lock.
            // A miss costs nothing lasting -- the safety walk re-finds the widget.
            std::unique_lock<std::mutex> lock(m_known_mx, std::defer_lock);
            for (int spin = 0; spin < 200 && !lock.try_lock(); ++spin)
            {
                std::this_thread::yield();
            }
            if (!lock.owns_lock())
            {
                return;
            }
            auto& v = m_known[which];
            if (v.size() >= 64)
            {
                std::erase_if(v, [](const LiveCand& k) { return !slot_live(k.obj, k.idx); });
            }
            v.push_back({o, idx});
        }
        // Live instances of map bodies (which=0) or bases (1). Update thread only: it may
        // walk. Walk results MERGE into the registry, so an instance constructed while the
        // walk ran is not lost.
        auto known_objects(int which, std::vector<UObject*>& out) -> void
        {
            out.clear();
            const auto now = std::chrono::steady_clock::now();
            const bool hook_live = m_constructs.load(std::memory_order_relaxed) > 0;
            if (!hook_live || now >= m_next_safety_walk[which])
            {
                UObjectGlobals::FindAllOf(which == 0 ? STR("WBP_Map_Body_C") : STR("WBP_Map_Base_C"), out);
                m_next_safety_walk[which] = now + std::chrono::seconds(60);
                std::vector<LiveCand> found;   // object reads OUTSIDE the lock
                found.reserve(out.size());
                for (auto* o : out)
                {
                    if (o)
                    {
                        found.push_back({o, o->GetInternalIndex()});
                    }
                }
                std::lock_guard<std::mutex> lock(m_known_mx);
                auto& v = m_known[which];
                for (const auto& f : found)
                {
                    if (std::none_of(v.begin(), v.end(), [&f](const LiveCand& k) { return k.obj == f.obj; }))
                    {
                        v.push_back(f);
                    }
                }
                std::erase_if(v, [](const LiveCand& k) { return !slot_live(k.obj, k.idx); });
                return;
            }
            std::lock_guard<std::mutex> lock(m_known_mx);
            auto& v = m_known[which];
            std::erase_if(v, [](const LiveCand& k) { return !slot_live(k.obj, k.idx); });
            out.reserve(v.size());
            for (const auto& k : v)
            {
                out.push_back(k.obj);
            }
        }
        // find_map found no visible body: a missed construct would leave the map blank
        // until the next safety walk, so pull that walk in to at most 10 s away.
        auto hurry_body_walk() -> void
        {
            const auto soon = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            if (m_next_safety_walk[0] > soon)
            {
                m_next_safety_walk[0] = soon;
            }
        }
        auto publish_find(const MapFind& f) -> void
        {
            std::lock_guard<std::mutex> lock(m_find_mx);
            m_pub_find = f;
            ++m_pub_seq;
        }
        // Prefetch the three POI point lists on the update thread while the map is open, so
        // a cold poi_objects cache (first open per world, the 5-minute backstop) never walks
        // on the game thread. Same freshness rule as poi_objects.
        auto prefetch_poi() -> void
        {
            static constexpr const wchar_t* kPoiCls[3] = {L"PalLocationPointFastTravel",
                                                          L"PalLocationPoint_BossTower",
                                                          L"PalLocationPoint_StandaloneBoss"};
            const auto now = std::chrono::steady_clock::now();
            for (size_t w = 0; w < 3; ++w)
            {
                {
                    std::lock_guard<std::mutex> lock(m_find_mx);
                    bool fresh = !m_pub_poi[w].empty() && now < m_pub_poi_at[w] + std::chrono::minutes(4);
                    for (const auto& c : m_pub_poi[w])
                    {
                        if (!fresh)
                        {
                            break;
                        }
                        fresh = slot_live(c.obj, c.idx);
                    }
                    if (fresh)
                    {
                        continue;
                    }
                }
                std::vector<UObject*> objs;
                UObjectGlobals::FindAllOf(kPoiCls[w], objs);
                std::vector<LiveCand> list;
                list.reserve(objs.size());
                for (auto* o : objs)
                {
                    if (o)
                    {
                        list.push_back({o, o->GetInternalIndex()});
                    }
                }
                std::lock_guard<std::mutex> lock(m_find_mx);
                m_pub_poi[w] = std::move(list);
                m_pub_poi_at[w] = now;
            }
        }
        // The game-thread map driver is alive: ran within 1.5 s.
        auto map_frame_alive() const -> bool
        {
            const std::chrono::steady_clock::time_point last{
                std::chrono::steady_clock::duration{m_last_map_frame.load(std::memory_order_relaxed)}};
            return m_minimap_fast && std::chrono::steady_clock::now() - last < std::chrono::milliseconds(1500);
        }
        auto find_map_timed(MapFind& f) -> void
        {
            PerfMax<std::atomic<long long>> perf{m_perf_find_map_max_us};
            f.open = find_map(f.root, f.body_canvas, f.mask, &f);
            if (f.open)
            {
                f.root_idx = f.root->GetInternalIndex();
                f.body_idx = f.body_canvas->GetInternalIndex();
                f.mask_idx = f.mask->GetInternalIndex();
                std::vector<UObject*> bases;
                known_objects(1, bases);
                f.bases.reserve(bases.size());
                for (auto* b : bases)
                {
                    if (b)
                    {
                        f.bases.push_back({b, b->GetInternalIndex()});
                    }
                }
            }
        }

        // Find the visible map body's root (screen-fixed canvas) + Canvas_MapBody
        // (pans/zooms) + Canvas_ForIcon_Mask.
        static auto read_body_bounds(UObject* body, MapBounds& out) -> bool
        {
            // FVector2D is two doubles on UE5 (LWC): Min @0x520, Max @0x530.
            auto* mn = body->GetValuePtrByPropertyNameInChain<double>(STR("MinLandScapePosition"));
            auto* mx = body->GetValuePtrByPropertyNameInChain<double>(STR("MaxLandScapePosition"));
            if (!mn || !mx)
            {
                return false;
            }
            const MapBounds b{mn[0], mn[1], mx[0], mx[1]};
            for (double v : {b.min_x, b.min_y, b.max_x, b.max_y})
            {
                if (v != v || std::abs(v) > 4e6)
                {
                    return false;
                }
            }
            if (b.max_x - b.min_x < 1e4 || b.max_y - b.min_y < 1e4)
            {
                return false;   // not filled yet (zeros before InitializeMapBody)
            }
            out = b;
            return true;
        }

        auto find_map(UObject*& out_root, UObject*& out_map_body_canvas, UObject*& out_mask_canvas,
                      MapFind* info = nullptr) -> bool
        {
            // Which map the screen shows (MainMap / Tree): WBP_Map_Base_C keeps one body per
            // map in a WidgetSwitcher, and a switcher leaves its children's own Visibility
            // alone -- so IsVisible is true for both and "most fast-travel pins" always
            // picked the main body, even with the Tree map up.
            std::wstring want;
            {
                std::vector<UObject*> bases;
                known_objects(1, bases);
                for (auto* b : bases)
                {
                    Engine::ParamsIsVisible bv{};
                    if (!b || !Engine::call(b, L"IsVisible", bv) || !bv.ReturnValue)
                    {
                        continue;
                    }
                    if (auto* n = b->GetValuePtrByPropertyNameInChain<FName>(STR("CurrentDisplayMapName")))
                    {
                        want = n->ToString();
                        if (want == L"None")
                        {
                            want.clear();
                        }
                        if (!want.empty())
                        {
                            break;
                        }
                    }
                }
            }
            std::vector<UObject*> bodies;
            known_objects(0, bodies);
            UObject* best_root = nullptr;
            UObject* best_mask = nullptr;
            UObject* best_body_canvas = nullptr;
            UObject* best_body = nullptr;
            std::wstring best_name;
            int best_pins = 0;
            for (auto* body : bodies)
            {
                if (!body)
                {
                    continue;
                }
                Engine::ParamsIsVisible vis{};
                if (!Engine::call(body, L"IsVisible", vis) || !vis.ReturnValue)
                {
                    continue;
                }
                auto** tree = body->GetValuePtrByPropertyNameInChain<UObject*>(STR("WidgetTree"));
                if (!tree || !*tree)
                {
                    continue;
                }
                auto** root = (*tree)->GetValuePtrByPropertyNameInChain<UObject*>(STR("RootWidget"));
                if (!root || !*root)
                {
                    continue;
                }
                UObject* body_canvas = Engine::find_descendant(*root, L"Canvas_MapBody");
                UObject* mask =
                    body_canvas ? Engine::find_descendant(body_canvas, L"Canvas_ForIcon_Mask", 0) : nullptr;
                if (!mask)
                {
                    continue;
                }
                int pins = 0;
                const int32_t n = Engine::children_count(mask);
                for (int32_t i = 0; i < n; ++i)
                {
                    if (Engine::class_name(Engine::child_at(mask, i)) == L"WBP_Map_IconFTTower_C")
                    {
                        ++pins;
                    }
                }
                std::wstring name;
                if (auto* mn = body->GetValuePtrByPropertyNameInChain<FName>(STR("MapName")))
                {
                    name = mn->ToString();
                }
                // The body the screen shows wins outright; pins only break ties (pooled
                // bodies) or decide when the map name can't be read.
                const int score = pins + 1 + ((!want.empty() && name == want) ? 1000000 : 0);
                if (score > best_pins)
                {
                    best_pins = score;
                    best_mask = mask;
                    best_body_canvas = body_canvas;
                    best_root = *root;
                    best_body = body;
                    best_name = std::move(name);
                }
            }
            if (info && best_body)
            {
                info->map_name = best_name;
                info->screen_map = want;
                info->map_kind = best_name.find(L"Tree") != std::wstring::npos ? 1 : 0;
                info->have_bounds = read_body_bounds(best_body, info->bounds);
            }
            out_root = best_root;
            out_map_body_canvas = best_body_canvas;
            out_mask_canvas = best_mask;
            if (!best_mask)
            {
                hurry_body_walk();
            }
            return best_mask != nullptr;
        }

        auto read_pins(UObject* mask, const wchar_t* cls, std::vector<Project::Vec2>& out) -> void
        {
            out.clear();
            const int32_t n = Engine::children_count(mask);
            for (int32_t i = 0; i < n; ++i)
            {
                UObject* c = Engine::child_at(mask, i);
                if (Engine::class_name(c) == cls)
                {
                    double x{}, y{};
                    if (Engine::slot_position(c, x, y))
                    {
                        out.push_back({x, y});
                    }
                }
            }
        }

        auto ensure_layer_canvas(UObject* map_body_canvas, UObject* mask) -> bool
        {
            if (m_layer_canvas)
            {
                return true;
            }
            auto* canvas_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
            if (!canvas_class)
            {
                log_once(L"CanvasPanel class not found");
                return false;
            }
            // Sweep any overlay WE left on THIS body from an earlier open. Palworld
            // pools and reuses WBP_Map_Body instances (find_map picks among several),
            // and the rebuild path nulls m_layer_canvas WITHOUT detaching the old
            // overlay -- so a reused body would otherwise carry a 2nd (3rd...) overlay
            // and draw every dot twice (the "doubled effigies/fast-travel" report).
            // We only ever touch the current LIVE body here, so this is dangling-safe.
            // Named + prefix-matched: StaticConstructObject may suffix the name ("_1")
            // when a just-swept overlay still holds it pending GC.
            std::vector<UObject*> stale;
            const int32_t nchild = Engine::children_count(map_body_canvas);
            for (int32_t i = 0; i < nchild; ++i)
            {
                UObject* c = Engine::child_at(map_body_canvas, i);
                if (c && Engine::widget_name(c).starts_with(L"Lodestone_Overlay"))
                {
                    stale.push_back(c);
                }
            }
            for (UObject* s : stale)
            {
                Engine::ParamsRemoveChild rc{s, false};
                Engine::call(map_body_canvas, L"RemoveChild", rc);
            }
            if (!stale.empty())
            {
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] swept {} stale overlay(s) off a reused map body\n"), stale.size());
            }
            FStaticConstructObjectParameters params{canvas_class, map_body_canvas};
            params.Name = FName(STR("Lodestone_Overlay"));
            m_layer_canvas = UObjectGlobals::StaticConstructObject(params);
            if (!m_layer_canvas)
            {
                log_once(L"layer canvas construction failed");
                return false;
            }
            m_layer_canvas_idx = m_layer_canvas->GetInternalIndex();
            // ⚠ SPEC 2.4: our icons live ONLY in our own canvas; the game's
            // Canvas_ForIcon_Mask children are rebuilt/iterated every open and
            // foreign widgets in there crash the second open (proven).
            Engine::ParamsAddChildToCanvas add{m_layer_canvas, nullptr};
            if (!Engine::call(map_body_canvas, L"AddChildToCanvas", add) || !add.ReturnValue)
            {
                log_once(L"AddChildToCanvas(map body) failed");
                m_layer_canvas = nullptr;
                return false;
            }
            m_layer_slot = add.ReturnValue;
            Engine::ParamsSetZOrder z{100};
            Engine::call(m_layer_slot, L"SetZOrder", z);
            std::fill(std::begin(m_mask_geom), std::end(m_mask_geom), 0);
            sync_layer_geometry(mask);   // proper Set* calls: they invalidate Slate
            Output::send<LogLevel::Default>(STR("[Lodestone] layer canvas created\n"));
            return true;
        }

        // Mirror the game's mask-canvas slot geometry (zoom/layout changes)
        // using the proper slot setters so Slate invalidates immediately.
        auto sync_layer_geometry(UObject* mask) -> void
        {
            if (!m_layer_slot)
            {
                return;
            }
            auto** mask_slot = mask->GetValuePtrByPropertyNameInChain<UObject*>(STR("Slot"));
            auto* layout = (mask_slot && *mask_slot)
                               ? (*mask_slot)->GetValuePtrByPropertyNameInChain<uint8_t>(STR("LayoutData"))
                               : nullptr;
            if (!layout)
            {
                return;
            }
            if (std::memcmp(m_mask_geom, layout, sizeof(m_mask_geom)) == 0)
            {
                return;
            }
            std::memcpy(m_mask_geom, layout, sizeof(m_mask_geom));
            const auto* margins = reinterpret_cast<const float*>(layout);        // FMargin
            const auto* anchors = reinterpret_cast<const double*>(layout + 16);  // FAnchors + alignment
            Engine::ParamsSetOffsets offs{margins[0], margins[1], margins[2], margins[3]};
            Engine::call(m_layer_slot, L"SetOffsets", offs);
            Engine::ParamsSetAnchors anch{anchors[0], anchors[1], anchors[2], anchors[3]};
            Engine::call(m_layer_slot, L"SetAnchors", anch);
            Engine::ParamsSetAlignment align{{anchors[4], anchors[5]}};
            Engine::call(m_layer_slot, L"SetAlignment", align);
        }

        // one dot: pooled construction, canvas attach, styling. Returns index or SIZE_MAX.
        //
        // `canvas` is where it draws; `world` is where it IS. Both are passed rather
        // than one derived from the other: the caller already holds the world point it
        // projected, and the nearest readout needs it back in world units.
        auto emit_dot(UClass* image_class, const Project::Vec2& canvas, const Project::Vec2& world,
                      const Engine::FLinearColor_& color, const wchar_t* icon, double base_size, bool visible,
                      int layer_id, double border_w = 0.0, const Engine::FLinearColor_* border_col = nullptr)
            -> size_t
        {
            const double px = canvas.x;
            const double py = canvas.y;
            UObject* dot = nullptr;
            if (m_emit_cursor < m_dots.size())
            {
                dot = m_dots[m_emit_cursor].widget;
            }
            else
            {
                FStaticConstructObjectParameters params{image_class, m_layer_canvas};
                dot = UObjectGlobals::StaticConstructObject(params);
                if (!dot)
                {
                    return SIZE_MAX;
                }
                Style::make_round(dot);
                m_dots.push_back(Dot{dot});
            }
            Dot& entry = m_dots[m_emit_cursor];
            const wchar_t* new_icon = g_icons_enabled ? icon : nullptr;
            // A pooled widget is reused for a DIFFERENT layer now that only the on-set is
            // emitted (bounded pool) -- but its painted brush still shows the previous
            // layer's icon. Clear icon_applied when the icon changes so paint_one repaints
            // it; otherwise, e.g., Oil dots kept the effigy icon the slot last held (Kenny).
            // Icons are string literals, so pointer compare is identity per layer.
            if (entry.icon != new_icon)
            {
                entry.icon_applied = false;
            }
            entry.icon = new_icon;
            entry.color = color;
            entry.base_size = base_size;
            entry.layer_id = layer_id;
            entry.backing = false;   // pooled slot: place_collectables re-marks its backings
            entry.base_hidden = !visible;
            entry.wx = world.x;
            entry.wy = world.y;
            // Icon-less dots (Notes backing) are solid discs -- round them to a true
            // circle at their size, or a big one reads as a "pink square". Icon'd dots
            // switch to Image draw type in paint_dot, so this is a no-op for them. An
            // optional ring border turns the backing into a proper map pin.
            if (!entry.icon)
            {
                if (border_w > 0.0 && border_col)
                {
                    Style::make_round(entry.widget, entry.base_size / 2.0, border_w, border_col->R,
                                      border_col->G, border_col->B, border_col->A);
                }
                else
                {
                    Style::make_round(entry.widget, entry.base_size / 2.0);
                }
            }

            Engine::ParamsAddChildToCanvas add{dot, nullptr};
            if (!Engine::call(m_layer_canvas, L"AddChildToCanvas", add) || !add.ReturnValue)
            {
                return SIZE_MAX;
            }
            entry.slot = add.ReturnValue;
            // A painted glyph keeps the layer colour; only painted item art is
            // white. An unpainted dot is the plain coloured box.
            const Engine::FLinearColor_ col_val =
                (entry.icon_applied && !Style::icon_is_glyph(entry.icon)) ? Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}
                                                                         : color;
            Engine::ParamsSetColorAndOpacity col{col_val};
            Engine::call(dot, L"SetColorAndOpacity", col);
            // Always create collapsed: apply_layer_visibility (map-open) or a toggle
            // reveals the on-layers afterwards, budgeted over frames (drain_reveals), so
            // a dense layer never flips thousands of children visible in one frame. The
            // `visible` arg still records eligibility via base_hidden above -- a collected
            // node stays hidden regardless of its layer toggle.
            Engine::ParamsSetVisibility vis{Engine::Vis_Collapsed};
            Engine::call(dot, L"SetVisibility", vis);
            Engine::ParamsSetAutoSize aut{false};
            Engine::call(entry.slot, L"SetAutoSize", aut);
            Engine::ParamsSetAlignment align{{0.5, 0.5}};
            Engine::call(entry.slot, L"SetAlignment", align);
            // Slot stays at base_size forever -- see dot_render_scale for why resizing
            // it cannot work. Zoom is handled by the render transform below.
            Engine::ParamsSetSize size{{entry.base_size, entry.base_size}};
            Engine::call(entry.slot, L"SetSize", size);
            Engine::ParamsSetRenderScale rs{{dot_render_scale(m_applied_zoom), dot_render_scale(m_applied_zoom)}};
            Engine::call(entry.widget, L"SetRenderScale", rs);
            Engine::ParamsSetPosition setpos{{px, py}};
            Engine::call(entry.slot, L"SetPosition", setpos);
            const size_t idx = m_emit_cursor++;
            auto it = m_layer_ranges.find(layer_id);
            if (it == m_layer_ranges.end())
            {
                m_layer_ranges.emplace(layer_id, std::make_pair(idx, idx + 1));
            }
            else if (it->second.second == idx)
            {
                it->second.second = idx + 1;   // still contiguous
            }
            else if (m_ranges_ok)
            {
                // A layer resumed after another one emitted. Ranges cannot describe
                // that, so stop using them everywhere rather than half-applying a
                // toggle -- which would look like the mod ignoring a checkbox.
                m_ranges_ok = false;
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] layer {} is not contiguous in the dot pool; per-layer ranges "
                        "disabled, toggles fall back to a full scan\n"),
                    layer_key(layer_id));
            }
            return idx;
        }

        // Map-open source for a live actor kind. scan_live_candidates already walks these four
        // classes on this thread, round-robin, for the compass (each list <= ~8 s old), so a
        // map open reuses its latest list -- dead entries dropped by slot_live -- instead of
        // walking again. A map open used to make four such walks (45-110 ms each, climbing all
        // session; 'live scans' was ~93 % of a 0.9-1.4 s open on 10-14). Falls back to a walk
        // only when there is no list yet (layer just turned on, world just loaded). Callers
        // skip layers that are off: the scan never walks those either, and turning one on
        // re-places (drain_pending_apply), which lands here with a fresh walk.
        auto live_objects(int kind, const wchar_t* cls, std::vector<UObject*>& out) -> void
        {
            out.clear();
            std::vector<LiveCand> cands;
            bool have = false;
            {
                std::lock_guard<std::mutex> lock(m_live_mx);
                if (m_live_cands_walked[kind])
                {
                    cands = m_live_cands[kind];
                    have = true;
                }
            }
            if (!have)
            {
                UObjectGlobals::FindAllOf(cls, out);
                return;
            }
            out.reserve(cands.size());
            for (const auto& c : cands)
            {
                if (slot_live(c.obj, c.idx))
                {
                    out.push_back(c.obj);
                }
            }
        }

        // The three location-point sets behind place_live_pois, kept per world. They are
        // plain UObjects registered once with the world, not streamed actors: 174 fast-travel
        // points, 8 towers and 5 sealed realms on every one of 61 opens in a 10-14 session.
        // Re-walked when any cached point has died, on a world change
        // (invalidate_world_caches), and every 5 minutes as a backstop.
        std::vector<LiveCand> m_poi_cache[3];
        std::chrono::steady_clock::time_point m_poi_cache_at[3]{};
        auto poi_objects(size_t which, const wchar_t* cls, std::vector<UObject*>& out) -> void
        {
            out.clear();
            auto& cache = m_poi_cache[which];
            const auto now = std::chrono::steady_clock::now();
            bool fresh = !cache.empty() && now < m_poi_cache_at[which] + std::chrono::minutes(5);
            for (const auto& c : cache)
            {
                if (!fresh)
                {
                    break;
                }
                fresh = slot_live(c.obj, c.idx);
            }
            if (fresh)
            {
                out.reserve(cache.size());
                for (const auto& c : cache)
                {
                    out.push_back(c.obj);
                }
                return;
            }
            // Cold: take the update thread's prefetch (prefetch_poi) if every point in it is
            // alive -- this runs on the game thread, where a 3-class walk is a visible hitch.
            {
                std::vector<LiveCand> pre;
                {
                    std::unique_lock<std::mutex> lock(m_find_mx, std::try_to_lock);
                    if (lock.owns_lock() && which < 3 && now < m_pub_poi_at[which] + std::chrono::minutes(5))
                    {
                        pre = m_pub_poi[which];
                    }
                }
                if (!pre.empty() && std::all_of(pre.begin(), pre.end(),
                                                [](const LiveCand& c) { return slot_live(c.obj, c.idx); }))
                {
                    cache = std::move(pre);
                    m_poi_cache_at[which] = now;
                    out.reserve(cache.size());
                    for (const auto& c : cache)
                    {
                        out.push_back(c.obj);
                    }
                    return;
                }
            }
            UObjectGlobals::FindAllOf(cls, out);   // no prefetch yet: walk (rare)
            cache.clear();
            for (auto* o : out)
            {
                if (o)
                {
                    cache.push_back({o, o->GetInternalIndex()});
                }
            }
            m_poi_cache_at[which] = now;
        }

        // Enumerate PalEgg loot actors currently streamed in and place a dot per
        // egg (projected from its world location). Returns the count placed.
        auto place_live_eggs(UClass* image_class) -> size_t
        {
            if (!m_calibration)
            {
                return 0;
            }
            if (!is_layer_on(kEggLayer))
            {
                return 0;   // see live_objects: an off layer is not scanned
            }
            std::vector<UObject*> eggs;
            live_objects(kLiveEgg, L"PalMapObjectPalEgg", eggs);
            size_t shown = 0;
            for (auto* egg : eggs)
            {
                double ex = 0, ey = 0, ez = 0;
                if (!egg || !Engine::actor_location(egg, ex, ey, ez) || (ex == 0 && ey == 0))
                {
                    continue;
                }
                const auto pos = project(ex, ey);
                if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                {
                    continue;
                }
                if (emit_dot(image_class, pos, {ex, ey}, {1.0f, 0.82f, 0.15f, 1.0f}, Data::kEggIcon, kEggDotPx,
                             true, kEggLayer) != SIZE_MAX)
                {
                    ++shown;
                }
            }
            return shown;
        }

        // Live POI layers, straight from the game's location points.
        //
        // The census settled the gate this depended on: 174 FastTravel points are
        // registered against 22 unlocked on a day-11 save, so undiscovered points do
        // exist in the location map and these layers need no extraction, no tables and
        // no embedded coordinates.
        //
        // Fast Travel shows only LOCKED points, by design. Vanilla builds a widget for
        // every point and hides the locked ones -- which is why calibration finds >100
        // FT pins on a character who has unlocked ~20 -- so drawing all 174 would just
        // stack our dots on top of vanilla's own icons. The locked ones are the entire
        // value: they are what is left to find.
        //
        // Only FastTravel has IsUnlockMapPoint (Pal.hpp:26047); on the others the call
        // fails, which is why locked_only is per-layer rather than assumed.
        struct PoiLayer
        {
            const wchar_t* cls;
            int layer_id;
            const wchar_t* icon;
            Engine::FLinearColor_ color;
            double px;
            bool locked_only;
        };

        auto place_live_pois(UClass* image_class) -> size_t
        {
            if (!m_calibration)
            {
                return 0;
            }
            static constexpr PoiLayer kPois[] = {
                {L"PalLocationPointFastTravel", kFastTravelLayer, kFastTravelIcon,
                 {0.40f, 0.85f, 1.00f, 1.0f}, kPoiDotPx, true},
                {L"PalLocationPoint_BossTower", kTowerLayer, kTowerIcon,
                 {1.00f, 0.45f, 0.85f, 1.0f}, kPoiDotPx, false},
                {L"PalLocationPoint_StandaloneBoss", kSealedLayer, kSealedIcon,
                 {0.70f, 0.55f, 1.00f, 1.0f}, kPoiDotPx, false},
            };
            // The LOCAL player's unlocked fast-travel set (per-player, replicated) -- the real
            // filter on a dedicated server, where IsUnlockMapPoint's world flag under-reports.
            std::unordered_set<std::wstring> ft_unlocked;
            const bool have_ft = Collected::gather_ft_unlocked(ft_unlocked, world_pc());
            size_t ft_by_player = 0, ft_by_worldflag = 0;   // diagnostic: which filter caught what
            size_t shown = 0;
            for (size_t pi = 0; pi < std::size(kPois); ++pi)
            {
                const auto& poi = kPois[pi];
                std::vector<UObject*> objs;
                poi_objects(pi, poi.cls, objs);
                // Total fast-travel points (all, locked+unlocked) = the badge denominator.
                if (poi.layer_id == kFastTravelLayer && !objs.empty())
                {
                    m_ft_total = static_cast<int>(objs.size());
                }
                size_t placed = 0;
                for (auto* o : objs)
                {
                    if (!o)
                    {
                        continue;
                    }
                    if (poi.locked_only)
                    {
                        // Skip a fast-travel point the player has unlocked, by EITHER source:
                        // the world/host flag (IsUnlockMapPoint, ~22 auto-opened) OR the local
                        // player's record (FastTravelPointID in FastTravelPointUnlockFlag) --
                        // the latter is what makes it correct on a dedicated server (Kenny: our
                        // compass kept showing towers he had personally unlocked).
                        Engine::ParamsIsUnlockMapPoint u{};
                        if (Engine::call(o, L"IsUnlockMapPoint", u) && u.ReturnValue)
                        {
                            ++ft_by_worldflag;
                            continue;
                        }
                        if (have_ft)
                        {
                            auto* id = o->GetValuePtrByPropertyNameInChain<FName>(STR("FastTravelPointID"));
                            if (id && ft_unlocked.contains(id->ToString()))
                            {
                                ++ft_by_player;
                                continue;   // the local player has unlocked this one
                            }
                        }
                    }
                    Engine::ParamsGetLocation g{};
                    if (!Engine::call(o, L"GetLocation", g) ||
                        (g.ReturnValue.X == 0.0 && g.ReturnValue.Y == 0.0))
                    {
                        continue;
                    }
                    m_poi_z[track_key(g.ReturnValue.X, g.ReturnValue.Y)] = g.ReturnValue.Z;
                    const auto pos = project(g.ReturnValue.X, g.ReturnValue.Y);
                    if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                    {
                        continue;
                    }
                    if (emit_dot(image_class, pos, {g.ReturnValue.X, g.ReturnValue.Y}, poi.color, poi.icon,
                                 poi.px, true, poi.layer_id) != SIZE_MAX)
                    {
                        ++placed;
                    }
                }
                Output::send<LogLevel::Default>(STR("[Lodestone] live POI: {:<34} {:>4} of {:>4} placed\n"),
                                                poi.cls, placed, objs.size());
                shown += placed;
            }
            // Diagnostic: the player-record set size + how many FT points each filter dropped.
            // If ft_unlock_set >> worldflag on a server, the player-record source is the fix.
            Output::send<LogLevel::Default>(
                STR("[Lodestone] FT unlock: player-record set={} (have={}), dropped {} by world-flag + {} "
                    "by player-record\n"),
                ft_unlocked.size(), have_ft ? 1 : 0, ft_by_worldflag, ft_by_player);
            // Fast-travel "found" = the points we skipped as already unlocked (by world flag
            // or the player's own record). Only trust it if the FT scan actually returned points.
            if (m_ft_total > 0)
            {
                m_ft_found = static_cast<int>(ft_by_worldflag + ft_by_player);
            }
            return shown;
        }

        size_t m_emit_cursor = 0;
        // Pool index where the LIVE-layer tail begins (eggs / live POIs / tracked Pal /
        // dungeons), recorded by place_dots right before the first live emit. Everything
        // below it (static layers + effigy/note collectables) is stable across a session;
        // refresh_live_layers rewinds to here to re-scan only the moving live layers on a
        // map reopen (a collected egg despawns, a just-unlocked tower drops out).
        size_t m_live_begin = 0;
        // layer id -> [begin, end) in m_dots.
        //
        // place_dots emits one layer at a time, so each layer owns a contiguous run
        // and a toggle only has to touch its own. That turns a click from ~7.6k
        // SetVisibility calls into the size of one layer -- and parity roughly doubles
        // the pool, so the full scan is what stops scaling, not the dot count.
        //
        // The contiguity is an INVARIANT OF THE EMIT ORDER, not of anything the type
        // system enforces: interleave two layers in place_dots and a range silently
        // swallows the other layer's dots, hiding them on a toggle. So emit_dot checks
        // it rather than trusting it, and m_ranges_ok going false falls everything back
        // to the full scan -- slow and correct beats fast and wrong.
        std::unordered_map<int, std::pair<size_t, size_t>> m_layer_ranges;
        bool m_ranges_ok = true;
        // Dots pending a staged visibility flip, EITHER direction. Changing a whole dense
        // layer's visibility in one frame spikes Slate and crashed the game -- first on a
        // reveal (RedBerry, 1939 dots), then on a bulk HIDE (Junk 2757 + Chest 700 toggled
        // off together, ~3400 collapses in one frame). Hiding is not free: collapsing a
        // child still dirties the parent's layout, so a burst of collapses hits the same
        // cliff as a burst of reveals. Both paths queue here and drain_reveals applies at
        // most kRevealBudget per frame, recomputing each dot's desired state at drain time
        // (so a toggle-off before its reveal drains just collapses instead -- no stale show).
        // Lotus (700) / Mushroom (353) flipped in one frame fine, so the cap sits under that.
        std::vector<size_t> m_reveal_queue;
        static constexpr size_t kRevealBudget = 250;
        static constexpr bool g_icons_enabled = true;

        // Written by the game-thread loader, read by the UE4SS thread. m_icons_ready
        // is the release/acquire handoff that publishes m_tex_index across them;
        // after it reads true the map is immutable, so no lock is needed.
        std::unordered_map<std::wstring, UObject*> m_tex_index;
        std::atomic<bool> m_icons_ready{false};
        int m_icon_attempts = 0;   // game thread only
        static constexpr int kIconLoadAttempts = 60;
        bool m_logged_first_icon = false;   // game thread only
        bool m_logged_paint = false;

        // No icon path is embedded in the generated data: the package directory is
        // derivable from the name prefix (Style::icon_dir), verified against the
        // pak's own FullDirectoryIndex.

        // Load an icon texture through the AssetRegistry.
        //
        // This is the call the upstream mod was missing. It concluded item icons
        // were "unreachable from the C++ side (Lua object-space barrier)" and
        // shipped colored dots instead -- but it only ever *enumerated resident*
        // objects via FindAllOf, and an unloaded asset is not resident, so it
        // always found zero. There is no barrier: UE4SS's Lua LoadAsset is a thin
        // wrapper over exactly these three calls (LuaMod.cpp), and
        // UAssetRegistry.hpp documents GetAsset as "responsible for loading all
        // assets into GUObjectArray" -- the same array FindAllOf walks. One
        // process, one object space. Enumerating is not loading.
        auto load_texture_asset(const wchar_t* short_name) -> UObject*
        {
            if (!short_name || !IsInGameThread())
            {
                return nullptr;
            }
            const wchar_t* dir = Style::icon_dir(short_name);
            if (!dir)
            {
                return nullptr;   // unknown family; caller falls back to a colour square
            }
            // "/Game/dir/Name.Name" -- package path plus object name within it
            std::wstring path{dir};
            path += short_name;
            path += L'.';
            path += short_name;

            auto* registry = static_cast<UAssetRegistry*>(UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer);
            if (!registry)
            {
                return nullptr;
            }
            FAssetData data = registry->GetAssetByObjectPath(FName(path.c_str(), FNAME_Add));
            // PackageName() version-dispatches internally; do NOT use ObjectPath(),
            // which is gone in 5.1+ and only logs a warning and returns NAME_None.
            if (data.PackageName().GetComparisonIndex().IsNone())
            {
                return nullptr;   // not in the registry -- or the call itself failed
            }
            UObject* asset = UAssetRegistryHelpers::GetAsset(data);
            if (!asset)
            {
                return nullptr;
            }
            // Pin it: a freshly loaded texture is unreferenced until Slate holds
            // the brush, and GC would collect it out from under the widget.
            if (auto* item = asset->GetObjectItem())
            {
                item->SetRootSet();
                item->SetGCKeep();
            }
            return asset;
        }

        // Load any asset by its full object path ("/Game/Dir/Name.Name"), not just an
        // icon short-name routed through Style::icon_dir. Same AssetRegistry+pin path as
        // load_texture_asset. Used for the terrain material (M_CapturedMaterial).
        auto load_object_by_path(const wchar_t* object_path) -> UObject*
        {
            if (!object_path || !IsInGameThread())
            {
                return nullptr;
            }
            auto* registry = static_cast<UAssetRegistry*>(UAssetRegistryHelpers::GetAssetRegistry().ObjectPointer);
            if (!registry)
            {
                return nullptr;
            }
            FAssetData data = registry->GetAssetByObjectPath(FName(object_path, FNAME_Add));
            if (data.PackageName().GetComparisonIndex().IsNone())
            {
                return nullptr;
            }
            UObject* asset = UAssetRegistryHelpers::GetAsset(data);
            if (!asset)
            {
                return nullptr;
            }
            if (auto* item = asset->GetObjectItem())
            {
                item->SetRootSet();
                item->SetGCKeep();
            }
            return asset;
        }

        // Resolve every icon once, on the GAME thread. Returns true when this
        // should stop being called: all resolved, or enough attempts that it is
        // clearly not going to work.
        //
        // There is deliberately no FindAllOf("Texture2D") resident-scan fallback.
        // Upstream's whole approach was that scan, and the log proved it hopeless:
        // 6333 Texture2D objects resident and not one of our 17 among them. Item
        // icons are not resident until something loads them, and the scan cannot
        // load. GetAsset returns an already-resident asset just as happily, so the
        // scan bought nothing but a 6333-object walk every retry.
        auto tick_load_icons() -> bool
        {
            if (m_icons_ready.load(std::memory_order_acquire))
            {
                return true;
            }
            ++m_icon_attempts;

            int resolved = 0, want = 0, loaded = 0;
            auto resolve_one = [&](const wchar_t* icon) {
                if (!icon)
                {
                    return;
                }
                ++want;
                if (m_tex_index.count(icon))
                {
                    ++resolved;
                    return;
                }
                if (auto* tex = load_texture_asset(icon))
                {
                    m_tex_index[icon] = tex;
                    ++resolved;
                    ++loaded;
                    if (!m_logged_first_icon)
                    {
                        m_logged_first_icon = true;
                        // What GetAsset hands back matters: the object path could
                        // resolve to the package rather than the Texture2D, and
                        // SetBrushFromTexture would silently do nothing with it.
                        auto* cls = tex->GetClassPrivate();
                        Output::send<LogLevel::Default>(STR("[Lodestone] first icon: {} (class {})\n"),
                                                        tex->GetFullName(),
                                                        cls ? cls->GetName() : STR("<null>"));
                    }
                }
            };
            for (const auto& l : Data::kLayers)
            {
                resolve_one(l.icon);
            }
            resolve_one(Data::kEffigyIcon);
            // Per-type effigy icons: each relic type is a distinct Pal statue (Lifmunk,
            // Lamball, Pengullet, ...) with its own item icon T_itemicon_Relic[_NN].
            for (const auto* relic_icon : Data::kRelicTypeIcon)
            {
                resolve_one(relic_icon);
            }
            resolve_one(Data::kNoteIcon);
            resolve_one(Data::kEggIcon);
            resolve_one(kFastTravelIcon);
            resolve_one(kTowerIcon);
            resolve_one(kSealedIcon);
            resolve_one(kDungeonIcon);
            resolve_one(kBossDungeonIcon);
            resolve_one(kLuckyIcon);
            resolve_one(kWaypointIcon);
            resolve_one(kSchematicIcon);
            resolve_one(kCatchIcon);
            resolve_one(kHuntIcon);
            resolve_one(L"T_icon_map_player");   // minimap heading arrow

            if (resolved == want)
            {
                // Publishes every m_tex_index write above to the UE4SS thread,
                // which only reads the map once this flag reads true.
                m_icons_ready.store(true, std::memory_order_release);
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] icons: {}/{} ready ({} loaded from pak) after {} tick(s)\n"), resolved, want,
                    loaded, m_icon_attempts);
                return true;
            }
            if (m_icon_attempts >= kIconLoadAttempts)
            {
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] icons: only {}/{} resolved after {} ticks -- the pak's directory index says "
                        "all {} assets exist, so this is the AssetRegistry call, not the paths. Colored dots.\n"),
                    resolved, want, m_icon_attempts, want);
                return true;   // give up; dots are a fine fallback
            }
            return false;   // registry may not be populated yet -- try again next frame
        }

        // The tracked Pal's face, T_<id>_icon_normal. Dot::icon keeps a raw pointer, so the
        // names live in a node-based set (stable addresses across TrackPal changes). Loaded
        // OUTSIDE tick_load_icons: a species without a face must not disable every icon.
        std::set<std::wstring> m_dyn_icon_names;
        std::unordered_map<std::wstring, int> m_dyn_icon_tries;
        auto track_pal_icon() -> const wchar_t*
        {
            if (g_track_pal.empty())
            {
                return nullptr;
            }
            const auto& name = *m_dyn_icon_names.insert(L"T_" + g_track_pal + L"_icon_normal").first;
            if (!m_tex_index.count(name) && IsInGameThread() && m_dyn_icon_tries[name] < 3)
            {
                ++m_dyn_icon_tries[name];
                if (auto* tex = load_texture_asset(name.c_str()))
                {
                    m_tex_index[name] = tex;
                }
                else if (m_dyn_icon_tries[name] == 3)
                {
                    Output::send<LogLevel::Default>(STR("[Lodestone] no face icon {} -- tracked Pal stays a dot\n"),
                                                    name);
                }
            }
            return m_tex_index.count(name) ? name.c_str() : nullptr;
        }

        auto layer_texture(const wchar_t* icon) -> UObject*
        {
            if (!icon)
            {
                return nullptr;
            }
            auto it = m_tex_index.find(icon);
            if (it != m_tex_index.end() && it->second)
            {
                return it->second;
            }
            return nullptr;
        }

        // Census of the game's own POI objects. This is the go/no-go for live POI
        // layers, and it is deliberately the same data path the feature would use.
        //
        // The question is not whether UPalLocationManager exists -- the reflection
        // dump settles that -- but whether UNDISCOVERED locations are registered. If
        // only visited ones are, live POIs degrade to a "places I've been" list and
        // the coordinates have to come from the pak instead.
        //
        // No TMap and no manager needed: every point is a UObject, so FindAllOf finds
        // them directly, and UPalLocationPointStatic carries its own FVector Location
        // (CXXHeaderDump Pal.hpp:26050). That sidesteps the TMap marshalling the Lua
        // probe warned it could not do.
        //
        // Reading it: if instances >> unlocked, undiscovered points ARE registered and
        // the whole POI plan is cheap. If instances ~= unlocked, they are not.
        // IsUnlockMapPoint() exists only on FastTravel; elsewhere the call fails and
        // unlocked stays 0, which is expected and not a finding.
        // ------------------------------------------------------ dev autoload
        //
        // Click "load world" without a human. Every in-game finding this project has
        // costs a full restart -- quit, launch, wait out splash/login/title, pick a
        // world, walk somewhere, open the map -- and a person has to do all of it. So
        // the loop runs at human speed, and only while a human is awake.
        //
        // This is NOT a click simulator. UPalGameInstance exposes the same call the
        // title menu makes (SelectWorldSaveDirectoryName, Pal.hpp:22352), and the
        // game's own log names the map it opens (/Game/Pal/Maps/MainWorld_5/
        // PL_MainWorld5, after Splash -> Login -> Title). So: select, then open.
        //
        // OFF unless settings.txt has AutoLoadWorld=<save dir>. It never ships on: a
        // mod that loads a save by itself is a bug to anyone but us, which is why the
        // key is absent by default rather than false.
        auto try_autoload() -> void
        {
            if (g_autoload_world.empty() || m_autoload_done)
            {
                return;
            }
            // Only at the title. Firing mid-game would yank the player out of a world
            // -- and the title is also the only place the selection means anything.
            if (!UObjectGlobals::FindFirstOf(STR("PalGameModeTitle")))
            {
                return;
            }
            auto* gi = UObjectGlobals::FindFirstOf(STR("PalGameInstance"));
            if (!gi)
            {
                return;
            }
            m_autoload_done = true;   // one shot, whatever happens below
            Engine::ParamsSelectWorldSaveDirectoryName sel{FString(g_autoload_world.c_str())};
            if (!Engine::call(gi, L"SelectWorldSaveDirectoryName", sel) || !sel.ReturnValue)
            {
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] autoload: SelectWorldSaveDirectoryName({}) rejected\n"),
                    g_autoload_world);
                return;
            }
            auto* gs = UObjectGlobals::StaticFindObject<UObject*>(
                nullptr, nullptr, STR("/Script/Engine.Default__GameplayStatics"));
            if (!gs)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] autoload: no GameplayStatics\n"));
                return;
            }
            // Check the frame before writing it. The last assumed layout was wrong by
            // four bytes and would have corrupted memory silently; assuming again here
            // would be choosing not to learn that.
            UFunction* fn = gs->GetFunctionByNameInChain(FName(STR("OpenLevel"), FNAME_Find));
            if (!fn)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] autoload: OpenLevel not found\n"));
                return;
            }
            bool ok = true;
            for (FProperty* p : fn->ForEachProperty())
            {
                const auto n = p->GetName();
                const int32_t off = p->GetOffset_Internal();
                int32_t want = -1;
                if (n == STR("WorldContextObject")) want = 0x00;
                else if (n == STR("LevelName")) want = 0x08;
                else if (n == STR("bAbsolute")) want = 0x10;
                else if (n == STR("Options")) want = 0x18;
                if (want >= 0 && off != want)
                {
                    ok = false;
                    Output::send<LogLevel::Warning>(
                        STR("[Lodestone] autoload: OpenLevel param {} @ {:#04x}, expected {:#04x}\n"), n, off,
                        want);
                }
            }
            if (!ok)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] autoload: layout mismatch, NOT calling\n"));
                return;
            }
            Engine::ParamsOpenLevel op{};
            op.WorldContextObject = gi;
            op.LevelName = FName(STR("PL_MainWorld5"), FNAME_Add);
            Engine::call(gs, L"OpenLevel", op);
            Output::send<LogLevel::Default>(STR("[Lodestone] autoload: selected {}, opening PL_MainWorld5\n"),
                                            g_autoload_world);
        }

        // Fetch the two live spawner DataTables the game already deserialized. The
        // Get*DataTable accessors live on UPalMasterDataTablesUtility (a
        // BlueprintFunctionLibrary), NOT UPalUtility -- calling the wrong CDO makes
        // Engine::call miss the function and return null (CXXHeaderDump/Pal.hpp:29559).
        // UE4SS resolves the RowMap offset, so callers read rows at the dump's struct
        // offsets without any fragile uasset parsing.
        auto spawner_tables(UDataTable*& placement, UDataTable*& wild) -> bool
        {
            placement = nullptr;
            wild = nullptr;
            auto* util = UObjectGlobals::StaticFindObject(
                nullptr, nullptr, STR("/Script/Pal.Default__PalMasterDataTablesUtility"));
            auto* world_ctx = world_pc();
            if (!util || !world_ctx)
            {
                return false;
            }
            struct DTArgs
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } gp{world_ctx, nullptr}, gw{world_ctx, nullptr};
            Engine::call(util, L"GetSpawnerPlacementDataTable", gp);
            Engine::call(util, L"GetWildSpawnerDataTable", gw);
            placement = static_cast<UDataTable*>(gp.ReturnValue);
            wild = static_cast<UDataTable*>(gw.ReturnValue);
            return placement && wild;
        }

        // Place a marker at every world spawn point of the currently-tracked Pal species
        // (g_track_pal). Joins the two spawner tables live at map-open: DT_PalWildSpawner
        // rows list up to 3 species (Pal_1/2/3) per SpawnerName; DT_PalSpawnerPlacement
        // rows carry a SpawnerName + world Location. So: collect the SpawnerNames whose
        // wild rows include the tracked species, then emit a dot at each placement with a
        // matching SpawnerName. Compares FNames as raw 8-byte keys (index+number) to
        // avoid ~8k ToString allocations on the placement pass. Row offsets from
        // CXXHeaderDump/Pal.hpp (placement :7730, wild :8709). Icon-less for now.
        // Nearest cave dungeons (Build 1.7). Source: FindAllOf(PalDungeonEntrance) -- the
        // entrance actors, world-partition streamed so FindAllOf returns only the ones near
        // the player (census: 18; PalDungeonPointMarker=0 and the subsystem TMap=0, both dead).
        // Cap to the nearest kDungeonMaxDots so a dense pocket can't flood the pool. Mirrors
        // place_live_pois' FindAllOf front-end + place_tracked_pal's nth_element cap. The
        // compass + nearest readout pick these up for free via compute_nearest (kDungeonLayer).
        // True for a fixed boss-instance entrance (APalDungeonFixedEntrance or a subclass),
        // false for a random cave. A class-chain FName compare: no reflection call, no
        // allocation, safe from either thread (the FName is built once, thread-safe static).
        static auto is_fixed_entrance(UObject* o) -> bool
        {
            static const FName kFixed(STR("PalDungeonFixedEntrance"), FNAME_Add);
            UStruct* s = o ? o->GetClassPrivate() : nullptr;
            for (int depth = 0; s && depth < 16; ++depth, s = s->GetSuperStruct())
            {
                if (s->GetNamePrivate() == kFixed)
                {
                    return true;
                }
            }
            return false;
        }

        auto place_nearest_dungeons(UClass* image_class) -> size_t
        {
            if (!m_calibration)
            {
                return 0;
            }
            const bool caves_on = is_layer_on(kDungeonLayer);
            const bool boss_on = is_layer_on(kBossDungeonLayer);
            if (!caves_on && !boss_on)
            {
                return 0;   // see live_objects: an off layer is not scanned
            }
            std::vector<UObject*> objs;
            live_objects(kLiveDungeon, L"PalDungeonEntrance", objs);
            std::vector<std::pair<double, double>> pts, boss_pts;
            for (auto* o : objs)
            {
                if (!o)
                {
                    continue;
                }
                const bool fixed = is_fixed_entrance(o);
                if (fixed ? !boss_on : !caves_on)
                {
                    continue;
                }
                double wx = 0, wy = 0, wz = 0;
                if (!Engine::actor_location(o, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                {
                    continue;
                }
                (fixed ? boss_pts : pts).push_back({wx, wy});
            }
            // Boss dungeons: every one, no cap (18 in the world, all loaded).
            size_t boss_shown = 0;
            for (const auto& [wx, wy] : boss_pts)
            {
                const auto pos = project(wx, wy);
                if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                {
                    continue;
                }
                if (emit_dot(image_class, pos, {wx, wy}, kBossDungeonColor, kBossDungeonIcon, kPoiDotPx, true,
                             kBossDungeonLayer) != SIZE_MAX)
                {
                    ++boss_shown;
                }
            }
            const size_t total = pts.size();
            double px = 0, py = 0, pz = 0;
            if (player_pos(px, py, pz) && pts.size() > kDungeonMaxDots)
            {
                std::nth_element(pts.begin(), pts.begin() + kDungeonMaxDots, pts.end(),
                                 [px, py](const auto& a, const auto& b) {
                                     const double da = (a.first - px) * (a.first - px) +
                                                       (a.second - py) * (a.second - py);
                                     const double db = (b.first - px) * (b.first - px) +
                                                       (b.second - py) * (b.second - py);
                                     return da < db;
                                 });
                pts.resize(kDungeonMaxDots);
            }
            size_t shown = 0;
            for (const auto& [wx, wy] : pts)
            {
                const auto pos = project(wx, wy);
                if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                {
                    continue;
                }
                if (emit_dot(image_class, pos, {wx, wy}, kDungeonColor, kDungeonIcon, kPoiDotPx, true,
                             kDungeonLayer) != SIZE_MAX)
                {
                    ++shown;
                }
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] dungeons: {} of {} nearby caves placed; boss dungeons: {} of {}\n"), shown, total,
                boss_shown, boss_pts.size());
            return shown + boss_shown;
        }

        // Solved-schematic set, refreshed off the player record. Cheap but not free (a
        // ProcessEvent + array walk), so re-read at most every 3 s -- the flag only changes
        // when the player actually loots a tower.
        std::unordered_set<std::wstring> m_schematic_done;
        std::chrono::steady_clock::time_point m_next_schematic_flags{};

        // `world_ctx`: a live player controller to ask through, when the caller already
        // holds one. Without it the lookup walks the whole object array to find one.
        auto refresh_schematic_done(UObject* world_ctx = nullptr) -> void
        {
            const auto now = std::chrono::steady_clock::now();
            if (now < m_next_schematic_flags)
            {
                return;
            }
            m_next_schematic_flags = now + std::chrono::seconds(3);
            std::unordered_set<std::wstring> got;
            if (Collected::gather_itempickup(got, world_ctx))
            {
                m_schematic_done = std::move(got);
            }
        }

        // Has this player already solved this tower? Keyed by the actor's own
        // LevelObjectInstanceId (APalLevelObjectActor, Pal.hpp:11545) -- the same GUID the
        // record's ItemPickupObtainForInstanceFlag entries are named after, so this matches
        // the way collected effigies/notes are dropped.
        auto schematic_is_done(UObject* actor) -> bool
        {
            if (!actor || m_schematic_done.empty())
            {
                return false;
            }
            const auto* g = actor->GetValuePtrByPropertyNameInChain<uint32_t>(STR("LevelObjectInstanceId"));
            return g && m_schematic_done.contains(Collected::guid_key(g));
        }

        // Nearest schematic puzzle towers. Source: FindAllOf(BP_LevelObject_ItemPickupTower_C)
        // -- world-partition streamed, so FindAllOf returns only the nearby loaded ones (no
        // static location table exists). Nearest-cap + bounds cull mirror place_nearest_dungeons;
        // compass + minimap + nearest readout pick these up via kSchematicLayer for free.
        auto place_nearest_schematics(UClass* image_class) -> size_t
        {
            if (!m_calibration)
            {
                return 0;
            }
            if (!is_layer_on(kSchematicLayer))
            {
                return 0;   // see live_objects: an off layer is not scanned
            }
            refresh_schematic_done(world_pc());
            std::vector<UObject*> objs;
            live_objects(kLiveSchematic, L"BP_LevelObject_ItemPickupTower_C", objs);
            std::vector<std::pair<double, double>> pts;
            size_t done = 0;
            for (auto* o : objs)
            {
                if (!o)
                {
                    continue;
                }
                if (g_schematic_hide_found && schematic_is_done(o))
                {
                    ++done;   // already looted: the layer is a "what's left" list
                    continue;
                }
                double wx = 0, wy = 0, wz = 0;
                if (!Engine::actor_location(o, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                {
                    continue;
                }
                pts.push_back({wx, wy});
            }
            const size_t total = pts.size();
            double px = 0, py = 0, pz = 0;
            if (player_pos(px, py, pz) && pts.size() > kSchematicMaxDots)
            {
                std::nth_element(pts.begin(), pts.begin() + kSchematicMaxDots, pts.end(),
                                 [px, py](const auto& a, const auto& b) {
                                     const double da = (a.first - px) * (a.first - px) +
                                                       (a.second - py) * (a.second - py);
                                     const double db = (b.first - px) * (b.first - px) +
                                                       (b.second - py) * (b.second - py);
                                     return da < db;
                                 });
                pts.resize(kSchematicMaxDots);
            }
            size_t shown = 0;
            for (const auto& [wx, wy] : pts)
            {
                const auto pos = project(wx, wy);
                if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                {
                    continue;
                }
                if (emit_dot(image_class, pos, {wx, wy}, kSchematicColor, kSchematicIcon, kPoiDotPx, true,
                             kSchematicLayer) != SIZE_MAX)
                {
                    ++shown;
                }
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] schematics: {} of {} nearby placed ({} solved hidden, flags={})\n"), shown, total,
                done, m_schematic_done.size());
            return shown;
        }

        // The rare filter + nearest pick over an already-gathered list of PalCharacters: keep
        // only the rare ("lucky") ones and return the nearest to (px,py) in world units.
        // rare/total feed the viability probe log (are lucky pals even visible on a
        // dedicated-server client?). IsRarePal is a no-arg bool getter on the replicated
        // IndividualParameter; skip an actor whose CharacterParameterComponent/
        // IndividualParameter is still null -- it replicates a beat after spawn (APalCharacter
        // has a CheckIndividualParameterReplicate timer).
        auto nearest_lucky_among(const std::vector<UObject*>& chars, double px, double py, double& out_wx,
                                 double& out_wy, double& out_dist, int& rare, int& total,
                                 std::vector<LiveCand>* all = nullptr) -> bool
        {
            total = static_cast<int>(chars.size());
            rare = 0;
            bool have = false;
            double best_d2 = 0.0;
            for (auto* c : chars)
            {
                if (!c)
                {
                    continue;
                }
                auto** comp = c->GetValuePtrByPropertyNameInChain<UObject*>(STR("CharacterParameterComponent"));
                if (!comp || !*comp)
                {
                    continue;
                }
                auto** indiv = (*comp)->GetValuePtrByPropertyNameInChain<UObject*>(STR("IndividualParameter"));
                if (!indiv || !*indiv)
                {
                    continue;
                }
                Engine::ParamsIsRarePal r{};
                if (!Engine::call(*indiv, L"IsRarePal", r) || !r.ReturnValue)
                {
                    continue;   // player / NPC / normal pal
                }
                // Wild only. The player's own lucky Pal -- in the party, 0 m away -- used
                // to win "nearest" every time and fire the range alert the moment it loaded.
                if (!is_wild(*indiv))
                {
                    continue;
                }
                ++rare;
                double wx = 0, wy = 0, wz = 0;
                if (!Engine::actor_location(c, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                {
                    continue;
                }
                const double d2 = (wx - px) * (wx - px) + (wy - py) * (wy - py);
                add_live_item(all, c, d2);
                if (!have || d2 < best_d2)
                {
                    have = true;
                    best_d2 = d2;
                    out_wx = wx;
                    out_wy = wy;
                }
            }
            if (have)
            {
                out_dist = std::sqrt(best_d2);
            }
            return have;
        }

        // Re-read the per-species capture counts at most every 5 s. Needs a live controller
        // to ask through; without one the previous counts stand.
        auto refresh_capture_counts(UObject* ctx) -> void
        {
            const auto now = std::chrono::steady_clock::now();
            if (!ctx || now < m_next_capture_read)
            {
                return;
            }
            m_next_capture_read = now + std::chrono::seconds(5);
            std::unordered_map<std::wstring, int32_t> got;
            if (Collected::gather_capture_counts(got, ctx))
            {
                m_capture_count = std::move(got);
                m_capture_ok = true;
            }
        }

        // Is this CharacterID a Pal, as opposed to a human NPC or a player? Asked of the
        // game's own character database once per id, then remembered. An answer that could
        // not be obtained is NOT remembered, so it is asked again next scan.
        auto is_pal_id(UObject* ctx, const FName& id, const std::wstring& id_str) -> bool
        {
            if (auto it = m_is_pal.find(id_str); it != m_is_pal.end())
            {
                return it->second;
            }
            auto* util =
                UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/Pal.Default__PalUtility"));
            struct
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } db{ctx, nullptr};
            if (!util || !ctx || !Engine::call(util, L"GetDatabaseCharacterParameter", db) || !db.ReturnValue)
            {
                return false;
            }
            struct
            {
                FName RowName{FName()};   // 0x00
                bool ReturnValue{};       // 0x08
            } q{};
            q.RowName = id;
            if (!Engine::call(db.ReturnValue, L"GetIsPal", q))
            {
                return false;
            }
            m_is_pal.emplace(id_str, q.ReturnValue);
            return q.ReturnValue;
        }

        // Where CharacterID and OwnerPlayerUId sit inside FPalIndividualCharacterSaveParameter,
        // read off the struct's own reflection data rather than hardcoded. Unresolved (-1)
        // leaves the Catch layer empty rather than guessing who owns what.
        struct SaveParamOffsets
        {
            int32_t character_id = -1;
            int32_t owner_uid = -1;
            bool looked_up = false;
        };
        static auto save_param_offsets() -> const SaveParamOffsets&
        {
            static SaveParamOffsets off;
            if (!off.looked_up)
            {
                off.looked_up = true;
                if (auto* s = UObjectGlobals::StaticFindObject<UStruct*>(
                        nullptr, nullptr, STR("/Script/Pal.PalIndividualCharacterSaveParameter")))
                {
                    for (FProperty* prop : s->ForEachProperty())
                    {
                        if (prop->GetName() == STR("CharacterID"))
                        {
                            off.character_id = prop->GetOffset_Internal();
                        }
                        else if (prop->GetName() == STR("OwnerPlayerUId"))
                        {
                            off.owner_uid = prop->GetOffset_Internal();
                        }
                    }
                }
            }
            return off;
        }

        // Wild = nobody owns it and it is not assigned to a base. If the save-parameter
        // layout could not be resolved the owner test is skipped, which is the old behaviour.
        static auto is_wild(UObject* indiv) -> bool
        {
            const SaveParamOffsets& off = save_param_offsets();
            if (off.owner_uid >= 0)
            {
                if (const auto* save = indiv->GetValuePtrByPropertyNameInChain<uint8_t>(STR("SaveParameter")))
                {
                    const auto* owner = reinterpret_cast<const uint32_t*>(save + off.owner_uid);
                    if ((owner[0] | owner[1] | owner[2] | owner[3]) != 0)
                    {
                        return false;
                    }
                }
            }
            if (const auto* camp = indiv->GetValuePtrByPropertyNameInChain<uint32_t>(STR("BaseCampId")))
            {
                if ((camp[0] | camp[1] | camp[2] | camp[3]) != 0)
                {
                    return false;
                }
            }
            return true;
        }

        // The Catch layer's pick: the nearest WILD Pal whose species the player has caught
        // fewer than CatchBelow times. Same actor list as the lucky scan. Skipped: anything
        // with an owner (party, base workers, other players' Pals), non-Pals (humans, the
        // players themselves), and Pals the game marks uncapturable or dead.
        // Every WILD, living Pal of the tracked species in the scanned character list (same
        // reads as nearest_uncaught_among below). `gone` gets the ones that are dead or owned.
        // `others` gets the wild, living Pals of a species that can be a tell.
        struct OtherPal
        {
            double x, y, z;
            std::wstring species;
        };
        auto gather_tracked(const std::vector<UObject*>& chars, std::vector<TrackHit>& live,
                            std::vector<UObject*>& gone, std::vector<OtherPal>& others) -> void
        {
            const SaveParamOffsets& off = save_param_offsets();
            if (off.character_id < 0 || g_track_pal.empty())
            {
                return;
            }
            const std::wstring want = Collected::species_key(g_track_pal);
            for (auto* c : chars)
            {
                if (!c || c == m_local_pawn)
                {
                    continue;
                }
                auto** comp = c->GetValuePtrByPropertyNameInChain<UObject*>(STR("CharacterParameterComponent"));
                if (!comp || !*comp)
                {
                    continue;
                }
                auto** indiv = (*comp)->GetValuePtrByPropertyNameInChain<UObject*>(STR("IndividualParameter"));
                if (!indiv || !*indiv)
                {
                    continue;
                }
                const auto* save = (*indiv)->GetValuePtrByPropertyNameInChain<uint8_t>(STR("SaveParameter"));
                if (!save)
                {
                    continue;
                }
                const FName id = *reinterpret_cast<const FName*>(save + off.character_id);
                std::wstring species = Collected::species_key(id.ToString());
                if (species != want)
                {
                    Engine::ParamsIsRarePal other_dead{};
                    double ox = 0, oy = 0, oz = 0;
                    if (m_tell_species.contains(species) && is_wild(*indiv) &&
                        !(Engine::call(*indiv, L"IsDead", other_dead) && other_dead.ReturnValue) &&
                        Engine::actor_location(c, ox, oy, oz) && (ox != 0.0 || oy != 0.0))
                    {
                        others.push_back({ox, oy, oz, std::move(species)});
                    }
                    continue;
                }
                Engine::ParamsIsRarePal dead{};
                if (!is_wild(*indiv) || (Engine::call(*indiv, L"IsDead", dead) && dead.ReturnValue))
                {
                    gone.push_back(c);
                    continue;
                }
                double wx = 0, wy = 0, wz = 0;
                if (!Engine::actor_location(c, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                {
                    continue;
                }
                live.push_back({c, wx, wy, wz});
            }
        }

        auto nearest_uncaught_among(const std::vector<UObject*>& chars, UObject* ctx, double px, double py,
                                    double& out_wx, double& out_wy, double& out_dist, std::wstring& out_species,
                                    int32_t& out_count, std::vector<LiveCand>* all = nullptr) -> bool
        {
            const SaveParamOffsets& off = save_param_offsets();
            if (!m_capture_ok || off.owner_uid < 0 || off.character_id < 0)
            {
                return false;   // no counts yet: pointing at every Pal would be worse than nothing
            }
            bool have = false;
            double best_d2 = 0.0;
            int owned = 0, not_pal = 0, enough = 0, wanted = 0;   // for the one-shot report below
            for (auto* c : chars)
            {
                if (!c)
                {
                    continue;
                }
                auto** comp = c->GetValuePtrByPropertyNameInChain<UObject*>(STR("CharacterParameterComponent"));
                if (!comp || !*comp)
                {
                    continue;
                }
                auto** indiv = (*comp)->GetValuePtrByPropertyNameInChain<UObject*>(STR("IndividualParameter"));
                if (!indiv || !*indiv)
                {
                    continue;
                }
                if (c == m_local_pawn)
                {
                    continue;   // the player
                }
                const auto* save = (*indiv)->GetValuePtrByPropertyNameInChain<uint8_t>(STR("SaveParameter"));
                if (!save)
                {
                    continue;
                }
                if (!is_wild(*indiv))
                {
                    ++owned;
                    continue;   // owned or working at a base: not something to go and catch
                }
                const FName id = *reinterpret_cast<const FName*>(save + off.character_id);
                const std::wstring id_str = id.ToString();
                // "None" is what a player character reports here -- and the database calls
                // it a Pal, so it has to be named. Seen live: the tracker pointed at the
                // player, 0 m away, whenever nothing else qualified.
                if (id_str == L"None" || !is_pal_id(ctx, id, id_str))
                {
                    ++not_pal;
                    continue;
                }
                const auto cit = m_capture_count.find(Collected::species_key(id_str));
                const int32_t count = cit == m_capture_count.end() ? 0 : cit->second;
                if (count >= g_catch_below)
                {
                    ++enough;
                    continue;
                }
                ++wanted;
                Engine::ParamsIsRarePal uncapturable{};   // same shape: no args, bool return
                if (Engine::call(*indiv, L"IsUncapturable", uncapturable) && uncapturable.ReturnValue)
                {
                    continue;
                }
                Engine::ParamsIsRarePal dead{};
                if (Engine::call(*indiv, L"IsDead", dead) && dead.ReturnValue)
                {
                    continue;
                }
                double wx = 0, wy = 0, wz = 0;
                if (!Engine::actor_location(c, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                {
                    continue;
                }
                const double d2 = (wx - px) * (wx - px) + (wy - py) * (wy - py);
                add_live_item(all, c, d2);
                if (!have || d2 < best_d2)
                {
                    have = true;
                    best_d2 = d2;
                    out_wx = wx;
                    out_wy = wy;
                    out_species = id_str;
                    out_count = count;
                }
            }
            // One line the first time there is something to say, so a build nobody has
            // watched yet shows whether each filter is doing its job.
            if (!m_catch_reported && !chars.empty())
            {
                m_catch_reported = true;
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] catch: first scan saw {} characters: {} owned, {} not Pals, {} already at "
                        "{}+ caught, {} still wanted; capture counts known for {} species\n"),
                    chars.size(), owned, not_pal, enough, g_catch_below, wanted, m_capture_count.size());
            }
            if (have)
            {
                out_dist = std::sqrt(best_d2);
            }
            return have;
        }

        // Map dot for the nearest lucky Pal (called from place_dots / refresh_live_layers).
        // Nearest-only. Logs the rare/total probe so a "0 rare of N" server result is visible.
        auto place_nearest_lucky(UClass* image_class) -> size_t
        {
            if (!m_calibration || !is_layer_on(kLuckyLayer))
            {
                return 0;   // see live_objects: an off layer is not scanned
            }
            double px = 0, py = 0, pz = 0;
            if (!player_pos(px, py, pz))
            {
                return 0;
            }
            double wx = 0, wy = 0, dist = 0;
            int rare = 0, total = 0;
            std::vector<UObject*> chars;
            live_objects(kLivePal, L"PalCharacter", chars);
            if (!nearest_lucky_among(chars, px, py, wx, wy, dist, rare, total))
            {
                Output::send<LogLevel::Default>(STR("[Lodestone] lucky: {} rare of {} pals (none nearby)\n"),
                                                rare, total);
                return 0;
            }
            const auto pos = project(wx, wy);
            if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
            {
                return 0;
            }
            const size_t idx =
                emit_dot(image_class, pos, {wx, wy}, kLuckyColor, kLuckyIcon, kPoiDotPx, true, kLuckyLayer);
            Output::send<LogLevel::Default>(STR("[Lodestone] lucky: {} rare of {} pals, nearest {:.0f}m\n"),
                                            rare, total, dist / 100.0);
            return idx != SIZE_MAX ? 1 : 0;
        }

        // Nearest of `objs` to (px,py) in world units (no filter). Shared by the egg +
        // dungeon live scans; lucky uses nearest_lucky_among (rare filter).
        auto nearest_among(const std::vector<UObject*>& objs, double px, double py, double& out_wx,
                           double& out_wy, double& out_dist, std::vector<LiveCand>* all = nullptr) -> bool
        {
            bool have = false;
            double best = 0.0;
            for (auto* o : objs)
            {
                if (!o)
                {
                    continue;
                }
                double wx = 0, wy = 0, wz = 0;
                if (!Engine::actor_location(o, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                {
                    continue;
                }
                const double d2 = (wx - px) * (wx - px) + (wy - py) * (wy - py);
                add_live_item(all, o, d2);
                if (!have || d2 < best)
                {
                    have = true;
                    best = d2;
                    out_wx = wx;
                    out_wy = wy;
                }
            }
            if (have)
            {
                out_dist = std::sqrt(best);
            }
            return have;
        }

        // The object-array walks behind refresh_live_nearest: one class per fire,
        // round-robin over the kinds some layer needs; a tracked Pal gets its own 1 s
        // clock plus a walk on request (m_track_want_walk). Runs on UE4SS's update
        // thread (from tick_map, inside its SEH guard). Measured on a 20 min session a
        // single walk costs 45-60 ms and climbs as the world streams in; with the player
        // lookup on top, doing this on the game thread froze it 75-120 ms every 2 s.
        // Only pointers and their object-array slots are gathered here -- no actor is
        // called off the game thread, and the walk itself is the same one find_map has
        // always done from this thread.
        auto scan_live_candidates() -> void
        {
            if (!m_live_player_ok.load())
            {
                return;   // title screen / loading: nobody to find things for
            }
            struct Kind
            {
                int layer;
                const wchar_t* cls;
            };
            static constexpr Kind kKinds[kLiveKinds] = {
                {kEggLayer, L"PalMapObjectPalEgg"},
                {kDungeonLayer, L"PalDungeonEntrance"},
                {kSchematicLayer, L"BP_LevelObject_ItemPickupTower_C"},
                {kLuckyLayer, L"PalCharacter"},
                {kChestLayer, L"PalMapObjectTreasureBox"},
            };
            // The Pal walk feeds three layers (Lucky, Catch, tracked Pal), the dungeon walk two.
            const bool tracking = !g_track_pal.empty() && is_layer_on(kPalSpeciesLayer);
            bool wanted[kLiveKinds];
            for (int k = 0; k < kLiveKinds; ++k)
            {
                wanted[k] = is_layer_on(kKinds[k].layer) ||
                            (k == kLivePal && (is_layer_on(kCatchLayer) || tracking)) ||
                            (k == kLiveDungeon && is_layer_on(kBossDungeonLayer));
                // Nothing needs this kind: publish one empty list, then leave it out of the
                // rotation. It used to keep its turn, so with eggs, dungeons and schematics
                // all off the Pal list was still only re-walked every 8 s.
                if (wanted[k])
                {
                    m_live_off_sent[k] = false;
                }
                else if (!m_live_off_sent[k])
                {
                    m_live_off_sent[k] = true;
                    std::lock_guard<std::mutex> lock(m_live_mx);
                    m_live_cands[k].clear();
                    m_live_cands_fresh[k] = true;
                    m_live_cands_walked[k] = false;
                }
            }
            // At most one walk per call. A tracked Pal has its own clock and goes first; at
            // one walk per ~300 ms tick the others still get theirs in between.
            const auto now = std::chrono::steady_clock::now();
            const auto rotate = std::chrono::milliseconds(
                std::max<long long>(200, static_cast<long long>(g_compass_live_sec * 1000.0 / 3.0)));
            int kind = -1;
            if (tracking && (m_track_want_walk.exchange(false) || now >= m_next_pal_walk))
            {
                kind = kLivePal;
                m_next_pal_walk = now + std::min<std::chrono::milliseconds>(kTrackWalk, rotate);
            }
            else if (wanted[kLiveChest] && (m_chest_want_walk.exchange(false) || now >= m_next_chest_walk))
            {
                kind = kLiveChest;
                m_next_chest_walk = now + kChestWalk;
            }
            else if (now >= m_next_live_walk)
            {
                m_next_live_walk = now + rotate;
                for (int step = 0; step < kLiveKinds && kind < 0; ++step)
                {
                    const int k = m_live_walk_idx;
                    m_live_walk_idx = (m_live_walk_idx + 1) % kLiveKinds;
                    if (wanted[k] && k != kLiveChest && !(tracking && k == kLivePal))
                    {
                        kind = k;
                    }
                }
            }
            if (kind < 0)
            {
                return;
            }
            std::vector<LiveCand> found;
            std::vector<UObject*> objs;
            UObjectGlobals::FindAllOf(kKinds[kind].cls, objs);
            found.reserve(objs.size());
            for (auto* o : objs)
            {
                if (o)
                {
                    found.push_back({o, o->GetInternalIndex()});
                }
            }
            std::lock_guard<std::mutex> lock(m_live_mx);
            m_live_cands[kind] = std::move(found);
            m_live_cands_fresh[kind] = true;
            m_live_cands_walked[kind] = true;
            if (kind == kLivePal)
            {
                m_pal_walk_at = now;
            }
            if (kind == kLiveChest)
            {
                m_chest_walk_at = now;
            }
        }

        // ---- Treasure chests: hide a looted one's icon until it respawns (Kenny 11-29).

        // Which server/save this is, so chests hidden in one world are not hidden in the
        // next. The game replicates it to every client. Empty = not known (yet).
        auto world_save_name() -> std::wstring
        {
            UObject* const pc = live_mm_pc();
            auto* gs = UObjectGlobals::StaticFindObject<UObject*>(nullptr, nullptr,
                                                                  STR("/Script/Engine.Default__GameplayStatics"));
            struct
            {
                UObject* WorldContextObject{};
                UObject* ReturnValue{};
            } p{pc, nullptr};
            if (!pc || !gs || !Engine::call_sized(gs, L"GetGameState", p) || !p.ReturnValue)
            {
                return {};
            }
            struct RawString   // FString: a TArray of characters, the terminator counted
            {
                const wchar_t* data;
                int32_t num, max;
            };
            const auto* name =
                p.ReturnValue->GetValuePtrByPropertyNameInChain<RawString>(STR("WorldSaveDirectoryName"));
            if (!name || !name->data || name->num < 2 || name->num > 256)
            {
                return {};
            }
            return std::wstring(name->data, static_cast<size_t>(name->num - 1));
        }

        // Is this chest actor a chest standing in the world? One with no live data behind
        // it, or handed back to the game's pool for reuse, is not -- though the actor can
        // still exist. Opened does not matter: it stays until it is removed.
        static auto chest_present(UObject* o, bool& opened) -> bool
        {
            opened = false;
            auto** model = o->GetValuePtrByPropertyNameInChain<UObject*>(STR("MapObjectModel"));
            if (!model || !*model)
            {
                return false;
            }
            // FPalMapObjectPoolSpawnState: bool bSpawnedInWorld @0, uint32 Revision @4. A
            // revision of 0 means the pool never touched it, and the flag says nothing.
            if (const auto* pool = o->GetValuePtrByPropertyNameInChain<uint8_t>(STR("PoolSpawnState")))
            {
                if (*reinterpret_cast<const uint32_t*>(pool + 4) > 0 && pool[0] == 0)
                {
                    return false;
                }
            }
            auto** concrete = (*model)->GetValuePtrByPropertyNameInChain<UObject*>(STR("ConcreteModel"));
            if (concrete && *concrete)
            {
                const auto* disposed = (*concrete)->GetValuePtrByPropertyNameInChain<uint8_t>(STR("bDisposed"));
                if (disposed && *disposed)
                {
                    return false;
                }
                const auto* open = (*concrete)->GetValuePtrByPropertyNameInChain<uint8_t>(STR("bOpened"));
                opened = open && *open;
            }
            return true;
        }

        // The chest spot this position belongs to, or -1 (enemy camps, fishing and dungeon
        // chests have none).
        static auto chest_spot(double x, double y, double z) -> int
        {
            const auto& layer = Data::kLayers[kChestLayer];
            for (size_t i = 0; i < layer.count; ++i)
            {
                const double dx = layer.points[i].x - x, dy = layer.points[i].y - y;
                if (dx * dx + dy * dy <= kChestMatch * kChestMatch)
                {
                    const int32_t sz = Data::kLayerZ[kChestLayer].z[i];
                    return sz == INT32_MIN || std::abs(sz - z) <= kChestMatchZ ? static_cast<int>(i) : -1;
                }
            }
            return -1;
        }

        auto chest_gone(int layer, size_t point) const -> bool
        {
            return layer == kChestLayer && m_chests.gone(static_cast<int>(point));
        }

        // 4 times a second: which chest spots near the player are empty now?
        auto tick_chests(double px, double py, double pz, std::chrono::steady_clock::time_point now) -> void
        {
            if (m_chest_world_check)
            {
                const std::wstring world = world_save_name();
                if (m_chest_world_until == std::chrono::steady_clock::time_point{})
                {
                    m_chest_world_until = now + std::chrono::seconds(10);
                }
                if (world.empty() && now < m_chest_world_until)
                {
                    return;   // not replicated yet: ask again before judging anything
                }
                if (world.empty() || world != m_chest_world)
                {
                    show_all_chests();
                    m_chests.clear();
                }
                m_chests.pause();
                m_chests_open.clear();
                m_chest_world = world;
                m_chest_world_check = false;
                m_chest_world_until = {};
                m_chest_list_at = {};   // wait for a list from this world
            }
            if (!is_layer_on(kChestLayer))
            {
                m_chests.pause();
                m_chest_list_at = {};
                return;
            }
            {
                std::lock_guard<std::mutex> lock(m_live_mx);
                if (m_live_cands_fresh[kLiveChest])
                {
                    m_live_cands_fresh[kLiveChest] = false;
                    m_chest_cands = m_live_cands[kLiveChest];
                    m_chest_list_at = m_live_cands_walked[kLiveChest] ? m_chest_walk_at
                                                                      : std::chrono::steady_clock::time_point{};
                }
            }
            if (m_chest_list_at == std::chrono::steady_clock::time_point{})
            {
                return;   // no scan yet: an empty list means nothing
            }
            const auto& layer = Data::kLayers[kChestLayer];
            std::unordered_set<int> here;
            for (const auto& c : m_chest_cands)
            {
                // Cheapest test first: other things share this class, and chest_present
                // looks several properties up by name.
                double x = 0, y = 0, z = 0;
                if (!slot_live(c.obj, c.idx) || !Engine::actor_location(c.obj, x, y, z) || (x == 0.0 && y == 0.0) ||
                    std::hypot(x - px, y - py) > Spots::kSane)
                {
                    continue;
                }
                const int spot = chest_spot(x, y, z);
                bool opened = false;
                if (spot < 0 || !chest_present(c.obj, opened))
                {
                    continue;
                }
                here.insert(spot);
                if (opened && m_chests_open.insert(spot).second)
                {
                    Output::send<LogLevel::Default>(STR("[Lodestone] chest at ({}, {}): opened, still there\n"),
                                                    layer.points[spot].x, layer.points[spot].y);
                }
            }
            auto ms = [](std::chrono::steady_clock::time_point t) -> int64_t {
                return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
            };
            for (size_t i = 0; i < layer.count; ++i)
            {
                const int spot = static_cast<int>(i);
                const int32_t sz = Data::kLayerZ[kChestLayer].z[i];
                const double dx = layer.points[i].x - px, dy = layer.points[i].y - py;
                const double dz = sz == INT32_MIN ? 0.0 : sz - pz;
                const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                const bool present = here.contains(spot);
                if (!present && dist > Spots::kMaxReach && !m_chests.known(spot))
                {
                    continue;
                }
                const auto change = m_chests.update(spot, present, dist, ms(now), ms(m_chest_list_at));
                if (change == Spots::Change::None)
                {
                    continue;
                }
                const bool gone = change == Spots::Change::Gone;
                const bool was_open = m_chests_open.erase(spot) > 0;
                show_chest(spot, !gone);
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] chest at ({}, {}): {}, {:.0f}m away ({} hidden now; farthest chest seen {:.0f}m)\n"),
                    layer.points[i].x, layer.points[i].y,
                    !gone      ? STR("back, icon shown")
                    : was_open ? STR("looted and removed, icon hidden")
                               : STR("none there, icon hidden"),
                    dist / 100.0, m_chests.gone_count(), m_chests.farthest() / 100.0);
            }
            if (m_chests.take_want_walk())
            {
                m_chest_want_walk.store(true);
            }
        }

        // Put a chest's big-map icon in line with the tracker. The rest of the HUD asks
        // chest_gone each time it draws. With the map closed only the flag changes;
        // opening it applies the flags.
        auto show_chest(int spot, bool show) -> void
        {
            const auto& p = Data::kLayers[kChestLayer].points[spot];
            const bool map_up = m_map_shown && !m_collapsed && m_layer_canvas &&
                                slot_live(m_layer_canvas, m_layer_canvas_idx);
            const size_t pooled = std::min(m_emit_cursor, m_dots.size());
            for (size_t i = 0; i < pooled; ++i)
            {
                Dot& d = m_dots[i];
                if (d.layer_id == kChestLayer && std::abs(d.wx - p.x) < 1.0 && std::abs(d.wy - p.y) < 1.0)
                {
                    d.base_hidden = !show;
                    if (map_up && d.slot)
                    {
                        apply_dot(i);
                    }
                    break;
                }
            }
            m_next_compass_recompute = {};
            m_next_world_items = {};
        }
        auto show_all_chests() -> void
        {
            for (size_t i = 0; i < Data::kLayers[kChestLayer].count; ++i)
            {
                if (m_chests.gone(static_cast<int>(i)))
                {
                    show_chest(static_cast<int>(i), true);
                }
            }
        }

        // Fold one Pal list into m_sights: match what is live, remember what dropped out,
        // forget what is gone. `walk_at` = when that list's walk started.
        auto update_sights(const std::vector<TrackHit>& live, const std::vector<UObject*>& gone, double px,
                           double py, double pz, std::chrono::steady_clock::time_point walk_at,
                           std::chrono::steady_clock::time_point now) -> void
        {
            if (m_sight_pal != g_track_pal)
            {
                m_sight_pal = g_track_pal;
                m_sights.clear();
                m_sight_dropped.clear();
                m_sight_count = -1;
            }
            // Dead or owned now: forget it at once.
            std::erase_if(m_sights, [&](const TrackSight& t) {
                if (std::find(gone.begin(), gone.end(), t.actor) == gone.end())
                {
                    return false;
                }
                m_sight_dropped.push_back(now);
                return true;
            });

            for (auto& t : m_sights)
            {
                t.live = false;
            }
            // Same actor first, for ALL of them, so a neighbour cannot take its entry.
            std::vector<const TrackHit*> fresh;
            auto refresh = [&](TrackSight& t, const TrackHit& h) {
                t = TrackSight{h.actor, h.x, h.y, h.z, now};
            };
            for (const auto& h : live)
            {
                auto it = std::find_if(m_sights.begin(), m_sights.end(),
                                       [&](const TrackSight& t) { return !t.live && t.actor == h.actor; });
                if (it != m_sights.end())
                {
                    refresh(*it, h);
                }
                else
                {
                    fresh.push_back(&h);
                }
            }
            // A Pal that comes back into sync range is a NEW actor: take over the nearest
            // remembered entry close by, else it is a new sighting.
            for (const TrackHit* h : fresh)
            {
                TrackSight* same = nullptr;
                double best = kTrackSameUU;
                for (auto& t : m_sights)
                {
                    const double d = std::hypot(t.x - h->x, t.y - h->y);
                    if (!t.live && d < best)
                    {
                        same = &t;
                        best = d;
                    }
                }
                if (same)
                {
                    refresh(*same, *h);
                    continue;
                }
                m_sights.push_back(TrackSight{h->actor, h->x, h->y, h->z, now});
                log_spotted(*h, px, py, now);
            }

            // Caught: the actor just vanishes, possibly from farther off than the check
            // below can see. The capture count says so (read every 5 s at most). One that
            // was already dropped in the last 15 s accounts for a catch; otherwise it was the
            // one that left the scan last, if that was recent.
            refresh_capture_counts(live_mm_pc());
            std::erase_if(m_sight_dropped, [&](const auto& t) { return now - t > std::chrono::seconds(15); });
            if (m_capture_ok)
            {
                const auto cit = m_capture_count.find(Collected::species_key(g_track_pal));
                const int32_t count = cit == m_capture_count.end() ? 0 : cit->second;
                for (int32_t k = m_sight_count; m_sight_count >= 0 && k < count; ++k)
                {
                    if (!m_sight_dropped.empty())
                    {
                        m_sight_dropped.pop_back();
                        continue;
                    }
                    auto last = m_sights.end();
                    for (auto it = m_sights.begin(); it != m_sights.end(); ++it)
                    {
                        if (!it->live && now - it->last_seen < std::chrono::seconds(30) &&
                            (last == m_sights.end() || it->last_seen > last->last_seen))
                        {
                            last = it;
                        }
                    }
                    if (last == m_sights.end())
                    {
                        break;
                    }
                    m_sights.erase(last);
                    Output::send<LogLevel::Default>(STR("[Lodestone] tracked Pal '{}': caught, forgotten\n"),
                                                    g_track_pal.c_str());
                }
                m_sight_count = count;
            }

            // Missing while we are right there (height counts: from high above it may not be
            // synced), in a walk started after the settle time: gone. Else keep it until it
            // times out.
            for (auto it = m_sights.begin(); it != m_sights.end();)
            {
                if (it->live)
                {
                    ++it;
                    continue;
                }
                const double dx = it->x - px, dy = it->y - py, dz = it->z - pz;
                const bool close = dx * dx + dy * dy + dz * dz <= kTrackReachUU * kTrackReachUU;
                if (!close)
                {
                    it->near_since = {};
                }
                else if (it->near_since == std::chrono::steady_clock::time_point{})
                {
                    it->near_since = now;
                }
                const bool checked = close && walk_at >= it->near_since + kTrackSettle;
                if (checked)
                {
                    m_sight_dropped.push_back(now);
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] tracked Pal '{}': not where it was last seen, forgotten\n"),
                        g_track_pal.c_str());
                }
                it = (checked || now - it->last_seen > kTrackRemember) ? m_sights.erase(it) : it + 1;
            }
        }

        // Hide the marked points another Pal clearly came from, unless a tracked one is
        // right there too. Kept hidden for as long as that Pal stays. Returns how many are new.
        auto apply_tells(const std::vector<OtherPal>& others, const std::vector<TrackHit>& live, double px,
                         double py, std::chrono::steady_clock::time_point now) -> size_t
        {
            if (others.empty() || m_track_areas.empty())
            {
                return 0;
            }
            // Only points around the player can have a loaded Pal next to them.
            constexpr double kNear = 50000.0;   // 500 m
            std::vector<SpawnTell::Point> pts;
            for (const auto& p : m_spawn_pts)
            {
                if (std::abs(p.x - px) <= kNear && std::abs(p.y - py) <= kNear)
                {
                    pts.push_back(p);
                }
            }
            size_t newly = 0;
            std::wstring who;
            for (const auto& o : others)
            {
                const int i = SpawnTell::owner(pts, o.x, o.y, o.z, [&](uint32_t area) {
                    const auto it = m_area_species.find(area);
                    return it != m_area_species.end() && it->second.contains(o.species);
                });
                ++m_tell_seen;
                m_tell_unclear += i == SpawnTell::kUnclear ? 1 : 0;
                if (i < 0)
                {
                    continue;   // not near a point that can spawn it, or could be either of two
                }
                ++m_tell_matched;
                const SpawnTell::Point& p = pts[static_cast<size_t>(i)];
                const auto area = m_track_areas.find(p.area);
                if (area == m_track_areas.end() || area->second.contains(o.species) ||
                    std::any_of(live.begin(), live.end(), [&](const TrackHit& h) {
                        return std::hypot(h.x - p.x, h.y - p.y) < kTrackOccupiedUU;
                    }))
                {
                    continue;   // not a marked point / comes with the tracked Pal / one is here
                }
                const uint64_t key = track_key(p.x, p.y);
                if (m_track_cleared.insert_or_assign(key, now).second)
                {
                    ++newly;
                    who = o.species;
                }
                m_track_told[key] = o.species;
                m_track_reach.erase(key);
            }
            // How well the matching works, for tuning SpawnTell's distances: counts every
            // look (about one a second per Pal), not different Pals.
            if (now >= m_next_tell_log)
            {
                m_next_tell_log = now + std::chrono::seconds(60);
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] spawn tells: {} looks at other Pals, {} matched to a point, {} unclear, "
                        "{} not near one; {} point(s) hidden by them\n"),
                    m_tell_seen, m_tell_matched, m_tell_unclear, m_tell_seen - m_tell_matched - m_tell_unclear,
                    m_track_told.size());
                m_tell_seen = m_tell_matched = m_tell_unclear = 0;
            }
            if (newly)
            {
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] tracked Pal '{}': {} spawn point(s) ruled out, another Pal spawned there "
                        "(last: {}) -- hidden for 10 min ({} hidden)\n"),
                    g_track_pal.c_str(), newly, who, m_track_cleared.size());
            }
            return newly;
        }

        // One line per new sighting. A point hidden here moments ago = kTrackSettle may be
        // too short. One next to a point a tell hid = that tell may have been wrong.
        auto log_spotted(const TrackHit& h, double px, double py, std::chrono::steady_clock::time_point now) -> void
        {
            const double dist = std::hypot(h.x - px, h.y - py) / 100.0;
            long long hid_ms = -1;
            for (const auto& t : m_track_pts)
            {
                const uint64_t key = track_key(t.x, t.y);
                const auto cit = m_track_cleared.find(key);
                const double off = std::hypot(h.x - t.x, h.y - t.y);
                if (cit == m_track_cleared.end() || off >= kTrackOccupiedUU)
                {
                    continue;
                }
                const auto told = m_track_told.find(key);
                if (told != m_track_told.end())
                {
                    if (off <= SpawnTell::kReach)
                    {
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] tracked Pal '{}' is {:.0f}m from a point ruled out by {} "
                                "(wrong tell?)\n"),
                            g_track_pal.c_str(), off / 100.0, told->second);
                    }
                    continue;   // not about kTrackSettle
                }
                const long long ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - cit->second).count();
                if (hid_ms < 0 || ms < hid_ms)
                {
                    hid_ms = ms;
                }
            }
            if (hid_ms >= 0 && hid_ms < 30000)
            {
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] tracked Pal '{}' SPOTTED live, {:.0f}m away -- a point there "
                        "was hidden {} ms ago (too soon?)\n"),
                    g_track_pal.c_str(), dist, hid_ms);
            }
            else
            {
                Output::send<LogLevel::Default>(STR("[Lodestone] tracked Pal '{}' SPOTTED live, {:.0f}m away\n"),
                                                g_track_pal.c_str(), dist);
            }
        }

        // Which tracked-Pal points we are standing at, and since when. Runs on every pass of
        // refresh_live_nearest (not just when a Pal list lands), so the settle time counts
        // from arrival; once it is up, asks the update thread for a walk right away.
        auto track_reach_tick(double px, double py, std::chrono::steady_clock::time_point now) -> void
        {
            std::unordered_map<uint64_t, TrackReach> here;   // rebuilt: drops points we left
            if (!g_track_pal.empty() && is_layer_on(kPalSpeciesLayer))
            {
                for (const auto& t : m_track_pts)
                {
                    const double dx = t.x - px, dy = t.y - py;
                    if (dx * dx + dy * dy > kTrackReachUU * kTrackReachUU || track_cleared(t.x, t.y, now))
                    {
                        continue;
                    }
                    const uint64_t key = track_key(t.x, t.y);
                    const auto it = m_track_reach.find(key);
                    TrackReach r = it != m_track_reach.end() ? it->second : TrackReach{now};
                    if (!r.asked && now >= r.since + kTrackSettle)
                    {
                        r.asked = true;
                        m_track_want_walk.store(true);
                    }
                    here.emplace(key, r);
                }
            }
            m_track_reach.swap(here);
        }

        // Refresh the compass's nearest-of-each for the ACTOR-based layers (eggs, dungeons,
        // schematics, lucky) WITHOUT opening the map -- they spawn/despawn/stream as the
        // player walks, so the map-open dot pool goes stale (Kenny: kept reopening the map
        // every ~100m to spot new eggs). Static layers (effigies/ores/notes) already track
        // live off the pool via compute_nearest, so they are not rescanned here.
        //
        // This is the game-thread half: it never walks the object array. It picks up
        // whatever scan_live_candidates published since last time, drops anything no
        // longer alive, and measures the rest. Results land in m_live_nearest for the
        // compass tick to inject after compute_nearest. Runs from the per-frame driver,
        // ungated by the compass toggle so the lucky alert still fires. NOT the map --
        // this touches only the small m_nearest set, never the map dot pool.
        auto refresh_live_nearest() -> void
        {
            const auto now = std::chrono::steady_clock::now();
            if (now < m_next_live_scan)
            {
                return;
            }
            m_next_live_scan = now + std::chrono::milliseconds(250);   // cheap unless a list is fresh
            // Times this call and, if it is the slowest so far, remembers which kinds it
            // handled -- so the cost line can say which layer a slow scan belonged to.
            struct LiveScope
            {
                Mod& mod;
                std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
                int kinds = 0;
                ~LiveScope()
                {
                    const long long us = std::chrono::duration_cast<std::chrono::microseconds>(
                                             std::chrono::steady_clock::now() - t0)
                                             .count();
                    if (us > mod.m_perf_live_max_us)
                    {
                        mod.m_perf_live_max_us = us;
                        mod.m_perf_live_kinds = kinds;
                    }
                }
            } perf{*this};
            double px = 0, py = 0, pz = 0, yaw = 0;
            bool has_yaw = false;
            if (!player_pose(px, py, pz, yaw, has_yaw))   // cached controller: no walk
            {
                // No player (title, loading): player_pose has just walked the object
                // array looking for one. Ask again at the old 2 s pace, not twice a second.
                m_next_live_scan = now + std::chrono::milliseconds(2000);
                m_live_player_ok.store(false);
                // Gone for a while = another world may be next. A short gap (a respawn, a
                // pawn swap) keeps what we remember.
                if (m_no_player_since == std::chrono::steady_clock::time_point{})
                {
                    m_no_player_since = now;
                }
                else if (now - m_no_player_since > std::chrono::seconds(10))
                {
                    m_sights.clear();
                }
                m_chests.pause();   // loading: an empty spot means nothing
                m_chest_world_check = true;   // even a short gap can be another world
                return;
            }
            m_no_player_since = {};
            m_live_player_ok.store(true);
            track_reach_tick(px, py, now);
            tick_chests(px, py, pz, now);

            static constexpr int kLayerOf[kLiveKinds] = {kEggLayer, kDungeonLayer, kSchematicLayer, kLuckyLayer,
                                                         kChestLayer};
            for (int kind = 0; kind < kLiveKinds; ++kind)
            {
                if (kind == kLiveChest)
                {
                    continue;   // tick_chests reads its own list
                }
                std::vector<LiveCand> cands;
                std::chrono::steady_clock::time_point pal_walk_at{};
                {
                    std::lock_guard<std::mutex> lock(m_live_mx);
                    if (!m_live_cands_fresh[kind])
                    {
                        continue;
                    }
                    m_live_cands_fresh[kind] = false;
                    cands = m_live_cands[kind];
                    pal_walk_at = m_pal_walk_at;
                }
                perf.kinds |= 1 << kind;
                // Keep only actors still alive in the slot they were found in. The walk
                // ran a moment ago on another thread; anything streamed out since is
                // dropped here without ever being dereferenced.
                std::vector<UObject*> objs;
                objs.reserve(cands.size());
                for (const auto& c : cands)
                {
                    if (slot_live(c.obj, c.idx))
                    {
                        objs.push_back(c.obj);
                    }
                }
                const int layer = kLayerOf[kind];
                LiveNearest ln{};
                std::vector<LiveCand> near_items, near_bosses;
                int rare = 0, total = 0;
                if (kind == kLiveDungeon)
                {
                    // One walk, two layers: random caves -> Dungeon, fixed boss instances ->
                    // Boss Dungeons.
                    std::vector<UObject*> caves, bosses;
                    for (auto* o : objs)
                    {
                        (is_fixed_entrance(o) ? bosses : caves).push_back(o);
                    }
                    LiveNearest bn{};
                    if (is_layer_on(kDungeonLayer))
                    {
                        ln.valid = nearest_among(caves, px, py, ln.wx, ln.wy, ln.dist, &near_items);
                    }
                    if (is_layer_on(kBossDungeonLayer))
                    {
                        bn.valid = nearest_among(bosses, px, py, bn.wx, bn.wy, bn.dist, &near_bosses);
                    }
                    m_live_nearest[kDungeonLayer] = ln;
                    m_live_nearest[kBossDungeonLayer] = bn;
                    m_live_items[kDungeonLayer] = std::move(near_items);
                    m_live_items[kBossDungeonLayer] = std::move(near_bosses);
                    continue;
                }
                if (!is_layer_on(layer))
                {
                    // leave ln invalid: the compass injection erases the layer
                }
                else if (kind == kLiveSchematic)
                {
                    // Skips towers this player has already solved so the compass/minimap
                    // point at the nearest one still WORTH walking to.
                    refresh_schematic_done(live_mm_pc());
                    double best = 0.0;
                    for (auto* o : objs)
                    {
                        if (g_schematic_hide_found && schematic_is_done(o))
                        {
                            continue;
                        }
                        double wx = 0, wy = 0, wz = 0;
                        if (!Engine::actor_location(o, wx, wy, wz) || (wx == 0.0 && wy == 0.0))
                        {
                            continue;
                        }
                        const double d2 = (wx - px) * (wx - px) + (wy - py) * (wy - py);
                        add_live_item(&near_items, o, d2);
                        if (!ln.valid || d2 < best)
                        {
                            ln.valid = true;
                            best = d2;
                            ln.wx = wx;
                            ln.wy = wy;
                        }
                    }
                    if (ln.valid)
                    {
                        ln.dist = std::sqrt(best);
                    }
                }
                else if (kind == kLivePal)
                {
                    ln.valid = nearest_lucky_among(objs, px, py, ln.wx, ln.wy, ln.dist, rare, total, &near_items);
                }
                else
                {
                    ln.valid = nearest_among(objs, px, py, ln.wx, ln.wy, ln.dist, &near_items);
                }
                m_live_nearest[layer] = ln;
                m_live_items[layer] = std::move(near_items);

                if (kind != kLivePal)
                {
                    continue;
                }
                // Catch: the same Pal list, filtered to wild Pals of a species the player
                // still has fewer than CatchBelow of.
                {
                    LiveNearest cn{};
                    std::vector<LiveCand> near_catch;
                    if (is_layer_on(kCatchLayer))
                    {
                        UObject* const pc = live_mm_pc();
                        refresh_capture_counts(pc);
                        std::wstring species;
                        int32_t count = 0;
                        cn.valid = pc && nearest_uncaught_among(objs, pc, px, py, cn.wx, cn.wy, cn.dist, species, count,
                                                                &near_catch);
                        // Say which one, when the target changes -- the compass shows a
                        // sphere and a distance, not a name. At most one line per 15 s.
                        if (cn.valid && species != m_catch_species && now >= m_next_catch_log)
                        {
                            m_catch_species = species;
                            m_next_catch_log = now + std::chrono::seconds(15);
                            Output::send<LogLevel::Default>(
                                STR("[Lodestone] catch: nearest is {} ({} caught, want {}), {:.0f}m\n"), species,
                                count, g_catch_below, cn.dist / 100.0);
                        }
                    }
                    m_live_nearest[kCatchLayer] = cn;
                    m_live_items[kCatchLayer] = std::move(near_catch);
                }
                // Track-one-Pal, live: a real one, seen now or lately, beats every spawn point
                // at any distance; reached points with none there are hidden for kTrackForget
                // and the next nearest takes over.
                {
                    LiveNearest tn{};
                    TrackKind target = TrackSpawn;
                    if (!g_track_pal.empty() && is_layer_on(kPalSpeciesLayer))
                    {
                        std::vector<TrackHit> live;
                        std::vector<UObject*> gone;
                        std::vector<OtherPal> others;
                        reset_cleared_if_retargeted();
                        gather_tracked(objs, live, gone, others);
                        update_sights(live, gone, px, py, pz, pal_walk_at, now);
                        const size_t told = apply_tells(others, live, px, py, now);
                        size_t newly = 0;
                        for (const auto& t : m_track_pts)
                        {
                            const uint64_t key = track_key(t.x, t.y);
                            const auto rit = m_track_reach.find(key);
                            if (rit == m_track_reach.end() || pal_walk_at < rit->second.since + kTrackSettle)
                            {
                                continue;   // not here, or this walk is too early to say "none"
                            }
                            if (std::any_of(live.begin(), live.end(), [&](const TrackHit& h) {
                                    return std::hypot(h.x - t.x, h.y - t.y) < kTrackOccupiedUU;
                                }))
                            {
                                continue;   // one is right here: keep the point
                            }
                            m_track_reach.erase(rit);
                            if (m_track_cleared.try_emplace(key, now).second)
                            {
                                ++newly;
                            }
                        }
                        if (newly)
                        {
                            Output::send<LogLevel::Default>(
                                STR("[Lodestone] tracked Pal '{}': reached {} spawn point(s) with none there -- "
                                    "hidden for 10 min ({} hidden)\n"),
                                g_track_pal.c_str(), newly, m_track_cleared.size());
                        }
                        // Nearest live one; none live, the nearest remembered one.
                        const TrackSight* pick = nullptr;
                        double pick_d = 0.0;
                        for (const auto& t : m_sights)
                        {
                            const double d = std::hypot(t.x - px, t.y - py);
                            if (!pick || (t.live != pick->live ? t.live : d < pick_d))
                            {
                                pick = &t;
                                pick_d = d;
                            }
                        }
                        if (pick)
                        {
                            target = pick->live ? TrackLive : TrackRemembered;
                            tn.valid = true;
                            tn.wx = pick->x;
                            tn.wy = pick->y;
                            tn.wz = pick->z;
                            tn.has_z = true;
                            tn.dist = pick_d;
                        }
                        if (newly || told || target != m_track_kind)
                        {
                            m_next_compass_recompute = {};   // show the new target now, not in up to 1 s
                        }
                        if (!pick)
                        {
                            double best = 0.0;
                            for (const auto& t : m_track_pts)
                            {
                                if (track_cleared(t.x, t.y, now))
                                {
                                    continue;
                                }
                                const double d2 = (t.x - px) * (t.x - px) + (t.y - py) * (t.y - py);
                                if (!tn.valid || d2 < best)
                                {
                                    tn.valid = true;
                                    best = d2;
                                    tn.wx = t.x;
                                    tn.wy = t.y;
                                    tn.wz = t.z;
                                    tn.has_z = true;
                                }
                            }
                            if (tn.valid)
                            {
                                tn.dist = std::sqrt(best);
                            }
                        }
                    }
                    m_live_nearest[kPalSpeciesLayer] = tn;
                    m_track_kind = target;
                }
                // Lucky: the range-alert latch (fires once per approach).
                const bool in_range = ln.valid && ln.dist < kLuckyRangeUU;
                const bool out_range = !ln.valid || ln.dist > kLuckyRangeUU + kLuckyHystUU;
                if (in_range && !m_lucky_in_range)
                {
                    m_lucky_in_range = true;
                    if (g_lucky_sound)
                    {
                        // Interim: log only. A real in-engine cue (PlaySound2D) is Build C -- an OS
                        // beep is a USER32 import (breaks compare_dll's allowlist) + unreliable on Proton.
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] LUCKY PAL in range! {:.0f}m ({} rare of {})\n"), ln.dist / 100.0, rare,
                            total);
                    }
                }
                else if (out_range)
                {
                    m_lucky_in_range = false;
                }
                // One summary per full cycle (on the lucky kind), Debug-only: at the default
                // CompassLiveSec that is a line every ~8 s for the whole session.
                if (g_debug)
                {
                    auto dm = [this](int l) {
                        auto it = m_live_nearest.find(l);
                        return (it != m_live_nearest.end() && it->second.valid) ? it->second.dist / 100.0 : -1.0;
                    };
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] live nearest (no map): egg={:.0f}m dungeon={:.0f}m boss-dungeon={:.0f}m "
                            "schematic={:.0f}m lucky={:.0f}m\n"),
                        dm(kEggLayer), dm(kDungeonLayer), dm(kBossDungeonLayer), dm(kSchematicLayer),
                        dm(kLuckyLayer));
                }
            }
        }

        // The species (Pals and humans) one DT_PalWildSpawner row spawns.
        static auto add_row_species(const uint8_t* row, std::unordered_set<std::wstring>& out) -> void
        {
            for (size_t off : {size_t{0x24}, size_t{0x2C}, size_t{0x44}, size_t{0x4C}, size_t{0x64}, size_t{0x6C}})
            {
                const auto* fn = reinterpret_cast<const FName*>(row + off);   // Pal_n / NPC_n
                if (!fn->GetComparisonIndex().IsNone())
                {
                    out.insert(Collected::species_key(fn->ToString()));
                }
            }
        }

        // m_spawn_pts + m_area_species, once: the tables never change while playing.
        auto build_spawn_tables(UDataTable* placement, UDataTable* wild) -> void
        {
            if (!m_spawn_pts.empty() && !m_area_species.empty())
            {
                return;
            }
            m_spawn_pts.clear();
            m_area_species.clear();
            for (auto& kv : wild->GetRowMap())
            {
                if (const uint8_t* row = kv.Value)
                {
                    add_row_species(row, m_area_species[*reinterpret_cast<const uint32_t*>(row + 0x10)]);
                }
            }
            for (auto& kv : placement->GetRowMap())
            {
                const uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                const uint32_t area = *reinterpret_cast<const uint32_t*>(row + 0x18);
                const double x = *reinterpret_cast<const double*>(row + 0x28);
                const double y = *reinterpret_cast<const double*>(row + 0x30);
                const double z = *reinterpret_cast<const double*>(row + 0x38);
                if (z >= -15000.0 && (x != 0.0 || y != 0.0) && m_area_species.contains(area))
                {
                    m_spawn_pts.push_back({x, y, z, area});
                }
            }
            Output::send<LogLevel::Default>(STR("[Lodestone] spawn points: {} in {} areas\n"), m_spawn_pts.size(),
                                            m_area_species.size());
        }

        auto place_tracked_pal(UClass* image_class) -> size_t
        {
            if (g_track_pal.empty() || !m_calibration)
            {
                return 0;
            }
            UDataTable* placement = nullptr;
            UDataTable* wild = nullptr;
            reset_cleared_if_retargeted();
            m_track_areas.clear();
            m_tell_species.clear();
            if (!spawner_tables(placement, wild))
            {
                return 0;
            }
            build_spawn_tables(placement, wild);
            // Match on FName ComparisonIndex (the 4-byte name id at offset 0 of every
            // FName -- stable regardless of the FName layout; Pal/Spawner names carry
            // Number 0, so the index alone identifies them). FNAME_Find: never mint a
            // name -- a typo'd TrackPal just finds nothing and marks nothing.
            const FName target(g_track_pal.c_str(), FNAME_Find);
            const uint32_t target_idx = *reinterpret_cast<const uint32_t*>(&target);
            // A spawner area (SpawnerName) rolls ONE of its rows by Weight (0x1C), and a row
            // may be day- or night-only (OnlyTime 0x20: 1 day, 2 night). Marking every area
            // that lists the Pal at all pointed Kenny at 5,327 spots for MimicDog, most where
            // it is a rare roll -- "couldn't find mimogs at all". So score each area by the
            // Pal's share of its weight and keep only the likeliest ones (>= half the best).
            struct AreaStat
            {
                double total = 0.0, mine = 0.0;
                int rows = 0, mine_rows = 0;
                bool day = false, night = false, anytime = false;
            };
            std::unordered_map<uint32_t, AreaStat> areas;
            std::unordered_map<uint32_t, std::unordered_set<std::wstring>> with_it;   // species in the Pal's own rows
            for (auto& kv : wild->GetRowMap())
            {
                uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                auto& a = areas[*reinterpret_cast<uint32_t*>(row + 0x10)];   // SpawnerName
                const float w = *reinterpret_cast<float*>(row + 0x1C);        // Weight
                const double wd = (w > 0.0f && w < 1e6f) ? static_cast<double>(w) : 0.0;
                a.total += wd;
                ++a.rows;
                for (size_t off : {size_t{0x24}, size_t{0x44}, size_t{0x64}})   // Pal_1/2/3
                {
                    if (*reinterpret_cast<uint32_t*>(row + off) == target_idx)
                    {
                        a.mine += wd;
                        ++a.mine_rows;
                        add_row_species(row, with_it[*reinterpret_cast<uint32_t*>(row + 0x10)]);
                        const uint8_t t = row[0x20];   // OnlyTime
                        (t == 1 ? a.day : t == 2 ? a.night : a.anytime) = true;
                        break;
                    }
                }
            }
            auto share = [](const AreaStat& a) {
                return a.total > 0.0 ? a.mine / a.total
                                     : (a.rows ? static_cast<double>(a.mine_rows) / a.rows : 0.0);
            };
            // Gather each listing area's surface points BEFORE scoring. Some areas list the
            // Pal but have no row in the placement table (MimicDog: 6 areas that roll only
            // Mimog -- dungeon/mimic spawners placed elsewhere). Scoring them set best = 100%,
            // the 50% cut then dropped every overworld area, and the map showed 0 of 0
            // (Kenny, 11-27). So only areas with a point you can walk to are scored.
            std::unordered_map<uint32_t, std::vector<TrackPt>> area_pts;
            size_t interior = 0;
            for (auto& kv : placement->GetRowMap())
            {
                uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                const uint32_t key = *reinterpret_cast<uint32_t*>(row + 0x18);   // SpawnerName
                const auto ait = areas.find(key);
                if (ait == areas.end() || !ait->second.mine_rows)
                {
                    continue;
                }
                const double wx = *reinterpret_cast<double*>(row + 0x28);   // Location.X
                const double wy = *reinterpret_cast<double*>(row + 0x30);   // Location.Y
                const double wz = *reinterpret_cast<double*>(row + 0x38);   // Location.Z
                if (wz < -15000.0)
                {
                    ++interior;   // dungeon interior (SPEC surface cut): its x/y is not where it shows
                    continue;
                }
                if (wx != 0.0 || wy != 0.0)
                {
                    area_pts[key].push_back({wx, wy, wz});
                }
            }
            double best_share = 0.0;
            size_t listed = 0, unplaced = 0;
            for (const auto& [k, a] : areas)
            {
                if (!a.mine_rows)
                {
                    continue;
                }
                ++listed;
                if (!area_pts.contains(k))
                {
                    ++unplaced;   // lists the Pal, but no surface point on the map
                    continue;
                }
                best_share = std::max(best_share, share(a));
            }
            if (!listed)
            {
                Output::send<LogLevel::Default>(STR("[Lodestone] tracked Pal '{}': no spawner rows\n"),
                                                g_track_pal.c_str());
                return 0;
            }
            const double keep_share = best_share * 0.5;
            std::vector<TrackPt> pts;
            size_t kept_areas = 0;
            bool any_day = false, any_night = false, any_time = false;
            for (const auto& [k, v] : area_pts)
            {
                const auto& a = areas[k];
                if (share(a) >= keep_share)
                {
                    ++kept_areas;
                    pts.insert(pts.end(), v.begin(), v.end());
                    const auto& with = m_track_areas[k] = with_it[k];
                    for (const auto& sp : m_area_species[k])
                    {
                        if (!with.contains(sp))
                        {
                            m_tell_species.insert(sp);
                        }
                    }
                    any_day |= a.day;
                    any_night |= a.night;
                    any_time |= a.anytime;
                }
            }
            const size_t total = pts.size();
            m_track_pts = pts;   // the live tracker (refresh_live_nearest) works from all of them
            const auto now_c = std::chrono::steady_clock::now();
            std::erase_if(pts, [&](const TrackPt& t) { return track_cleared(t.x, t.y, now_c); });
            const size_t checked = total - pts.size();
            double px = 0, py = 0, pz = 0;
            if (player_pos(px, py, pz) && pts.size() > kPalMaxDots)
            {
                std::nth_element(pts.begin(), pts.begin() + kPalMaxDots, pts.end(),
                                 [px, py](const TrackPt& a, const TrackPt& b) {
                                     const double da = (a.x - px) * (a.x - px) + (a.y - py) * (a.y - py);
                                     const double db = (b.x - px) * (b.x - px) + (b.y - py) * (b.y - py);
                                     return da < db;
                                 });
                pts.resize(kPalMaxDots);
            }
            size_t shown = 0;
            const wchar_t* const pal_icon = track_pal_icon();
            for (const auto& t : pts)
            {
                const double wx = t.x, wy = t.y;
                const auto pos = project(wx, wy);
                if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                {
                    continue;
                }
                if (emit_dot(image_class, pos, {wx, wy}, kPalColor, pal_icon, kPalDotPx, true,
                             kPalSpeciesLayer) != SIZE_MAX)
                {
                    ++shown;
                }
            }
            if (m_sight_pal == g_track_pal)
            {
                for (const auto& t : m_sights)
                {
                    const auto pos = project(t.x, t.y);
                    if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                    {
                        continue;
                    }
                    emit_dot(image_class, pos, {t.x, t.y}, kPalColor, pal_icon, kPoiDotPx, true, kPalSpeciesLayer);
                }
            }
            const wchar_t* when = (any_time || (any_day && any_night)) ? STR("any time")
                                  : any_night                          ? STR("NIGHT only")
                                                                       : STR("DAY only");
            Output::send<LogLevel::Default>(
                STR("[Lodestone] tracked Pal '{}': nearest {} of {} spawn points in the {} likeliest of {} areas "
                    "(best {:.0f}% of an area's spawns, kept >= {:.0f}%; {}; {} dungeon-interior points cut; "
                    "{} areas with no map point skipped; {} checked with none there, hidden for now)\n"),
                g_track_pal.c_str(), shown, total, kept_areas, listed, best_share * 100.0, keep_share * 100.0, when,
                interior, unplaced, checked);
            return shown;
        }

        // ---- Hunting grounds. The spawn tables are read once (they do not change while the
        // game runs); the stops are planned again only when the list of needed species
        // changes, about 2.5 ms for his 65 (native test on real data). Game thread, or the
        // fallback driver under the state lock.
        struct HuntSpecies
        {
            std::wstring key;    // species_key, as in m_capture_count
            std::wstring name;
        };
        Hunt::World m_hunt;
        std::vector<HuntSpecies> m_hunt_species;
        std::vector<Hunt::Want> m_hunt_want;
        std::vector<Hunt::Stop> m_hunt_stops;
        std::unordered_set<std::wstring> m_hunt_bred;   // names PalBreed can breed right now
        int m_hunt_version = 0;                         // +1 each time the stops are planned
        std::chrono::steady_clock::time_point m_next_hunt{};
        struct HuntLabel
        {
            UObject* text = nullptr;
            int32_t idx = -1;
            UObject* slot = nullptr;
            UObject* parent = nullptr;   // only compared
            std::wstring cur;
            bool shown = false;
        };
        HuntLabel m_hunt_labels[Hunt::kMaxStops];

        auto build_hunt_world() -> void
        {
            if (!m_hunt.points.empty())
            {
                return;
            }
            build_pal_display();   // species list + names, once per session
            UDataTable* placement = nullptr;
            UDataTable* wild = nullptr;
            if (m_pal_species.empty() || !spawner_tables(placement, wild))
            {
                return;   // not loaded yet: the next map open tries again
            }
            const auto t0 = std::chrono::steady_clock::now();
            Hunt::World w;
            std::vector<HuntSpecies> species;
            std::unordered_map<std::wstring, int> by_key;
            for (const auto& id : m_pal_species)
            {
                // Quest copies, human NPCs and BOSS_ ids have no name of their own. No names
                // at all = the lookup is unavailable: take everything rather than nothing.
                if (!m_pal_named.empty() && !m_pal_named.contains(id))
                {
                    continue;
                }
                auto key = Collected::species_key(id);
                if (by_key.emplace(key, static_cast<int>(species.size())).second)
                {
                    species.push_back({std::move(key), display_name(id)});
                }
            }
            w.species = species.size();
            std::unordered_map<uint32_t, int> area_of;   // SpawnerName -> index
            std::vector<double> total;
            std::unordered_map<std::wstring, int> seen_id;   // id -> species, -1 = not one
            for (auto& kv : wild->GetRowMap())
            {
                uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                const auto [it, fresh] = area_of.emplace(*reinterpret_cast<uint32_t*>(row + 0x10),
                                                         static_cast<int>(w.areas.size()));
                if (fresh)
                {
                    w.areas.emplace_back();
                    total.push_back(0.0);
                }
                const auto area = static_cast<size_t>(it->second);
                const float weight = *reinterpret_cast<float*>(row + 0x1C);
                if (!(weight > 0.0f && weight < 1e6f))
                {
                    continue;
                }
                total[area] += weight;
                const bool night = row[0x20] == 2;   // OnlyTime
                std::vector<int> here;               // a row listing one species twice counts once
                for (size_t off : {size_t{0x24}, size_t{0x44}, size_t{0x64}})   // Pal_1/2/3
                {
                    const auto* fn = reinterpret_cast<const FName*>(row + off);
                    if (fn->GetComparisonIndex().IsNone())
                    {
                        continue;
                    }
                    const std::wstring id = fn->ToString();
                    auto known = seen_id.find(id);
                    if (known == seen_id.end())
                    {
                        const auto sp = by_key.find(Collected::species_key(id));
                        known = seen_id.emplace(id, sp == by_key.end() ? -1 : sp->second).first;
                    }
                    const int sp = known->second;
                    if (sp >= 0 && std::find(here.begin(), here.end(), sp) == here.end())
                    {
                        here.push_back(sp);
                    }
                }
                for (int sp : here)
                {
                    auto& shares = w.areas[area];
                    auto at = std::find_if(shares.begin(), shares.end(),
                                           [sp](const Hunt::Share& x) { return x.species == sp; });
                    if (at == shares.end())
                    {
                        shares.push_back({sp, 0.0, 0.0});
                        at = shares.end() - 1;
                    }
                    at->any += weight;
                    at->by_day += night ? 0.0 : weight;
                }
            }
            for (size_t a = 0; a < w.areas.size(); ++a)
            {
                for (auto& x : w.areas[a])
                {
                    x.any /= total[a];   // > 0: only a row with a weight adds a share
                    x.by_day /= total[a];
                }
            }
            for (auto& kv : placement->GetRowMap())
            {
                uint8_t* row = kv.Value;
                // SpawnerType Common + PlacementType Field: no bosses, no dungeons.
                if (!row || row[0x20] != 0 || row[0x21] != 0)
                {
                    continue;
                }
                const auto it = area_of.find(*reinterpret_cast<uint32_t*>(row + 0x18));
                const double x = *reinterpret_cast<double*>(row + 0x28);
                const double y = *reinterpret_cast<double*>(row + 0x30);
                const double z = *reinterpret_cast<double*>(row + 0x38);
                if (it == area_of.end() || z < -15000.0 || (x == 0.0 && y == 0.0) ||
                    !(std::abs(x) < 1e7 && std::abs(y) < 1e7))
                {
                    continue;
                }
                w.points.push_back({x, y, z, it->second});
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] hunting grounds: {} species, {} areas, {} field spots read in {}us\n"),
                species.size(), w.areas.size(), w.points.size(),
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                    .count());
            m_hunt = std::move(w);
            m_hunt_species = std::move(species);
        }

        // PalBreed's plan, when that mod is installed next to this one: what it can breed
        // from the Pals you hold goes last. No file = nothing is moved.
        auto read_hunt_bred() -> void
        {
            std::wstring p = settings_path();   // ...\\Mods\\Lodestone\\settings.txt
            for (int up = 0; up < 2; ++up)
            {
                const auto slash = p.find_last_of(L"\\/");
                if (slash == std::wstring::npos)
                {
                    return;
                }
                p.resize(slash);
            }
            std::ifstream f((p + L"\\PalBreed\\Scripts\\plan.txt").c_str());
            m_hunt_bred = f ? Hunt::breedable(f) : std::unordered_set<std::wstring>{};
        }

        auto hunt_count(int species) const -> int
        {
            const auto it = m_capture_count.find(m_hunt_species[static_cast<size_t>(species)].key);
            return it == m_capture_count.end() ? 0 : it->second;
        }

        // Plan the stops again if the needed species changed since last time.
        auto refresh_hunt() -> void
        {
            if (m_hunt.points.empty() || !m_capture_ok)
            {
                return;   // no counts yet: every species would look needed
            }
            std::vector<Hunt::Want> want(m_hunt_species.size(), Hunt::Want::No);
            size_t first = 0, last = 0;
            for (size_t i = 0; i < want.size(); ++i)
            {
                if (hunt_count(static_cast<int>(i)) < g_catch_below)
                {
                    const bool bred = m_hunt_bred.contains(m_hunt_species[i].name);
                    want[i] = bred ? Hunt::Want::Last : Hunt::Want::First;
                    ++(bred ? last : first);
                }
            }
            if (m_hunt_version > 0 && want == m_hunt_want)
            {
                return;
            }
            const auto t0 = std::chrono::steady_clock::now();
            m_hunt_want = std::move(want);
            m_hunt_stops = Hunt::plan(m_hunt, m_hunt_want);
            ++m_hunt_version;
            std::unordered_set<int> covered;
            for (const auto& stop : m_hunt_stops)
            {
                for (const auto& f : stop.found)
                {
                    covered.insert(f.species);
                }
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] hunting grounds: {} wild species under {} ({} of them breedable now); {} stops cover "
                    "{} (planned in {}us)\n"),
                first + last, g_catch_below, last, m_hunt_stops.size(), covered.size(),
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0)
                    .count());
            for (size_t i = 0; i < m_hunt_stops.size(); ++i)
            {
                const auto& stop = m_hunt_stops[i];
                Output::send<LogLevel::Default>(
                    STR("[Lodestone]   stop {}: map ({}, {}): {}\n"), i + 1,
                    std::llround((stop.y - 158000.0) / 459.0), std::llround((stop.x + 123888.0) / 459.0),
                    hunt_text(stop.found, L", ", 20));
            }
        }

        // "Snock 2/5", "Felbat 0/5 (night, can breed)"... at most `max`, then "+3 more".
        // One caught up since the stops were planned is left out.
        auto hunt_text(const std::vector<Hunt::Found>& found, const wchar_t* between, size_t max) const -> std::wstring
        {
            std::wstring out;
            size_t shown = 0, more = 0;
            for (const auto& f : found)
            {
                const int count = hunt_count(f.species);
                if (count >= g_catch_below)
                {
                    continue;
                }
                if (shown >= max)
                {
                    ++more;
                    continue;
                }
                const auto sp = static_cast<size_t>(f.species);
                const bool bred = sp < m_hunt_want.size() && m_hunt_want[sp] == Hunt::Want::Last;
                out += shown++ ? between : L"";
                out += m_hunt_species[sp].name + L" " + std::to_wstring(count) + L"/" +
                       std::to_wstring(g_catch_below);
                out += f.night && bred ? L" (night, can breed)" : f.night ? L" (night)" : bred ? L" (can breed)" : L"";
            }
            if (more > 0)
            {
                out += between;
                out += L"+" + std::to_wstring(more) + L" more";
            }
            return out;
        }

        auto place_hunt(UClass* image_class) -> size_t
        {
            if (!is_layer_on(kHuntLayer) || !m_calibration)
            {
                return 0;
            }
            build_hunt_world();
            read_hunt_bred();
            refresh_capture_counts(world_pc());
            refresh_hunt();
            size_t placed = 0;
            for (const auto& stop : m_hunt_stops)
            {
                const auto pos = project(stop.x, stop.y);   // NaN on the other map
                if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                {
                    continue;
                }
                placed += emit_dot(image_class, pos, {stop.x, stop.y}, kHuntColor, kHuntIcon, kHuntDotPx, true,
                                   kHuntLayer) != SIZE_MAX;
            }
            return placed;
        }

        // Under each stop on the big map: its rank and what to catch there. Map open only,
        // after the overlay canvas is known to be alive. A stop planned since the map was
        // opened has no icon until it is reopened, so a label only goes under an icon.
        auto tick_hunt_labels() -> void
        {
            std::vector<uint64_t> dots;
            if (is_layer_on(kHuntLayer) && m_calibration)
            {
                const size_t pooled = std::min(m_emit_cursor, m_dots.size());
                for (size_t i = 0; i < pooled; ++i)
                {
                    if (m_dots[i].layer_id == kHuntLayer)
                    {
                        dots.push_back(track_key(m_dots[i].wx, m_dots[i].wy));
                    }
                }
            }
            for (size_t i = 0; i < Hunt::kMaxStops; ++i)
            {
                HuntLabel& l = m_hunt_labels[i];
                if (l.text && (l.parent != m_layer_canvas || !slot_live(l.text, l.idx)))
                {
                    l = HuntLabel{};   // went with the old map
                }
                std::wstring text;
                Project::Vec2 pos{std::nan(""), std::nan("")};
                if (i < m_hunt_stops.size())
                {
                    const auto& stop = m_hunt_stops[i];
                    if (std::find(dots.begin(), dots.end(), track_key(stop.x, stop.y)) != dots.end())
                    {
                        pos = project(stop.x, stop.y);
                        text = hunt_text(stop.found, L"\n", 4);
                    }
                }
                const bool want = !text.empty() && pos.x == pos.x && pos.y == pos.y;
                if (want && !l.text)
                {
                    auto* txt_class =
                        UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.TextBlock"));
                    if (!txt_class)
                    {
                        return;
                    }
                    FStaticConstructObjectParameters params{txt_class, m_layer_canvas};
                    UObject* made = UObjectGlobals::StaticConstructObject(params);
                    Engine::ParamsAddChildToCanvas add{made, nullptr};
                    if (!made || !Engine::call(m_layer_canvas, L"AddChildToCanvas", add) || !add.ReturnValue)
                    {
                        return;
                    }
                    l.text = made;
                    l.idx = made->GetInternalIndex();
                    l.slot = add.ReturnValue;
                    l.parent = m_layer_canvas;
                    l.shown = true;   // a new widget is visible
                    Engine::ParamsSetAutoSize aut{true};
                    Engine::call(l.slot, L"SetAutoSize", aut);
                    Engine::ParamsSetAlignment al{{0.5, 0.0}};
                    Engine::call(l.slot, L"SetAlignment", al);
                    Engine::ParamsSetTextColor tc{{1.0f, 0.88f, 0.55f, 1.0f}, 0};
                    Engine::call(l.text, L"SetColorAndOpacity", tc);
                    Engine::ParamsSetJustification j{1};   // centre
                    Engine::call(l.text, L"SetJustification", j);
                    struct
                    {
                        Engine::FVector2D_ Pivot{0.5, 0.0};   // shrink toward the icon
                    } pivot;
                    Engine::call_sized(l.text, L"SetRenderTransformPivot", pivot);
                    Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                    Engine::call(l.text, L"SetVisibility", v);
                }
                if (!l.text)
                {
                    continue;
                }
                if (want)
                {
                    text = L"#" + std::to_wstring(i + 1) + L"\n" + text;
                    if (text != l.cur)
                    {
                        Engine::ParamsSetText st{FText(text.c_str())};
                        Engine::call(l.text, L"SetText", st);
                        l.cur = text;
                    }
                    const double scale = dot_render_scale(m_applied_zoom);
                    Engine::ParamsSetRenderScale rs{{scale * 0.6, scale * 0.6}};
                    Engine::call(l.text, L"SetRenderScale", rs);
                    Engine::ParamsSetPosition at{{pos.x, pos.y + kHuntDotPx * 0.5 * scale}};
                    Engine::call(l.slot, L"SetPosition", at);
                }
                if (want != l.shown)
                {
                    Engine::ParamsSetVisibility v{want ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                    Engine::call(l.text, L"SetVisibility", v);
                    l.shown = want;
                }
            }
        }

        // Every 5 s once the tables are read (a map open reads them): catching the fifth of
        // a species changes the stops without opening the map.
        auto tick_hunt(std::chrono::steady_clock::time_point now) -> void
        {
            if (now < m_next_hunt || m_hunt.points.empty() ||
                !(is_layer_on(kHuntLayer) || (m_focus.on && m_focus.layer == kHuntLayer)))
            {
                return;
            }
            m_next_hunt = now + std::chrono::seconds(5);
            refresh_capture_counts(live_mm_pc());
            refresh_hunt();
        }

        // Enumerate every distinct species the wild spawner table can place -- the exact
        // set a player can track -- so the panel picker (#40) lists real, findable Pals
        // rather than a hardcoded guess. Reads the same DT_PalWildSpawner used by
        // place_tracked_pal: each row lists up to 3 species at Pal_1/2/3 (0x24/0x44/0x64,
        // FNames). std::set gives A-Z order + dedup. Built once per session (cached), on
        // the UE4SS thread, only once the tables have loaded (needs a world). Cheap: one
        // pass over ~1.7k rows, ToString only on non-None slots.
        auto build_pal_species() -> void
        {
            if (!m_pal_species.empty())
            {
                return;   // cached for the session
            }
            UDataTable* placement = nullptr;
            UDataTable* wild = nullptr;
            if (!spawner_tables(placement, wild) || !wild)
            {
                return;   // tables not loaded yet; retry next layout
            }
            std::set<std::wstring> names;
            for (auto& kv : wild->GetRowMap())
            {
                uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                for (size_t off : {size_t{0x24}, size_t{0x44}, size_t{0x64}})   // Pal_1/2/3
                {
                    const auto* fn = reinterpret_cast<const FName*>(row + off);
                    if (fn->GetComparisonIndex().IsNone())
                    {
                        continue;   // empty species slot
                    }
                    std::wstring nm = fn->ToString();
                    if (!nm.empty() && nm != STR("None"))
                    {
                        names.insert(std::move(nm));
                    }
                }
            }
            m_pal_species.assign(names.begin(), names.end());
            Output::send<LogLevel::Default>(STR("[Lodestone] pal picker: {} trackable species\n"),
                                            m_pal_species.size());
        }

        // Split a camelCase internal name into words ("SheepBall" -> "Sheep Ball"). The
        // fallback display when the localized lookup is unavailable -- still far more
        // readable than the raw enum Kenny complained about.
        static auto prettify_internal(const std::wstring& s) -> std::wstring
        {
            std::wstring out;
            for (size_t i = 0; i < s.size(); ++i)
            {
                const wchar_t c = s[i];
                if (i > 0 && c >= L'A' && c <= L'Z' && s[i - 1] >= L'a' && s[i - 1] <= L'z')
                {
                    out.push_back(L' ');
                }
                out.push_back(c);
            }
            return out;
        }

        // Resolve localized Pal display names once per session (SheepBall -> Lamball) via
        // the reflected UPalMasterDataTablesUtility::GetLocalizedText(WorldContext,
        // PalMonsterName, FName). Self-instrumenting + graceful: it verifies the reflected
        // frame against our struct (the last assumed UFunction layout was off by four
        // bytes), logs how many names resolved, and falls back to prettify_internal for
        // any that come back empty -- so the picker is always readable even if the row-key
        // format needs a follow-up. The FText return is read with ToString() (the safe one).
        auto build_pal_display() -> void
        {
            if (m_pal_display_built)
            {
                return;
            }
            build_pal_species();
            if (m_pal_species.empty())
            {
                return;   // tables not loaded yet; try again next time the menu opens
            }
            m_pal_display_built = true;   // one attempt per session regardless of outcome

            // Params frame for GetLocalizedText. Natural layout; verified below before use.
            struct GLT
            {
                UObject* WorldContextObject;   // 0x00
                uint8_t TextCategory;          // 0x08  EPalLocalizeTextCategory::PalMonsterName = 4
                FName TextId;                  // 0x0C
                FText ReturnValue;             // 0x18
            };
            UObject* util = UObjectGlobals::StaticFindObject<UObject*>(
                nullptr, nullptr, STR("/Script/Pal.Default__PalMasterDataTablesUtility"));
            UObject* ctx = world_pc();
            UFunction* fn = util ? util->GetFunctionByNameInChain(FName(STR("GetLocalizedText"), FNAME_Find))
                                 : nullptr;
            bool can_call = (util && ctx && fn);
            if (fn)
            {
                for (FProperty* p : fn->ForEachProperty())
                {
                    const auto n = p->GetName();
                    const int32_t off = p->GetOffset_Internal();
                    int32_t want = -1;
                    if (n == STR("WorldContextObject")) want = static_cast<int32_t>(offsetof(GLT, WorldContextObject));
                    else if (n == STR("TextCategory")) want = static_cast<int32_t>(offsetof(GLT, TextCategory));
                    else if (n == STR("TextId")) want = static_cast<int32_t>(offsetof(GLT, TextId));
                    else if (n == STR("ReturnValue")) want = static_cast<int32_t>(offsetof(GLT, ReturnValue));
                    if (want >= 0 && off != want)
                    {
                        can_call = false;
                        Output::send<LogLevel::Warning>(
                            STR("[Lodestone] pal names: GetLocalizedText param {} @ {:#04x}, struct {:#04x}\n"), n,
                            off, want);
                    }
                }
            }
            int resolved = 0;
            for (const auto& internal : m_pal_species)
            {
                std::wstring disp;
                if (can_call)
                {
                    // DT_PalNameText keys are "PAL_NAME_<id>" (PAL_NAME_MimicDog -> "Mimog",
                    // read from the pak). The bare id finds no row, and GetLocalizedText then
                    // echoes the id back -- 11-27 log: "482 of 482 localized" yet
                    // "MimicDog -> MimicDog". So ask with the prefix first, then the bare id,
                    // and never count an echo of what we asked as a real name.
                    for (const std::wstring key : {L"PAL_NAME_" + internal, internal})
                    {
                        GLT p{};
                        p.WorldContextObject = ctx;
                        p.TextCategory = 4;   // PalMonsterName
                        p.TextId = FName(key.c_str(), FNAME_Add);
                        util->ProcessEvent(fn, &p);
                        std::wstring got = p.ReturnValue.ToString();
                        if (!got.empty() && got != STR("None") && got != key && got != internal)
                        {
                            disp = std::move(got);
                            break;
                        }
                    }
                }
                if (disp.empty())
                {
                    disp = prettify_internal(internal);
                }
                else
                {
                    ++resolved;
                    m_pal_named.insert(internal);
                }
                m_pal_display[internal] = std::move(disp);
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] pal names: {} of {} localized{}\n"), resolved, m_pal_species.size(),
                can_call ? STR("") : STR(" (reflected lookup unavailable -- prettified)"));
            for (const wchar_t* probe : {STR("MimicDog"), STR("SheepBall"), STR("CandleGhost")})
            {
                auto it = m_pal_display.find(probe);
                if (it != m_pal_display.end())
                {
                    Output::send<LogLevel::Default>(STR("[Lodestone] pal name sample: {} -> {}\n"), probe, it->second);
                }
            }
        }

        // The name to show for an internal species id: localized if resolved, else the
        // prettified internal name (never the raw enum).
        auto display_name(const std::wstring& internal) const -> std::wstring
        {
            auto it = m_pal_display.find(internal);
            return it != m_pal_display.end() ? it->second : prettify_internal(internal);
        }

        // Staged layer state while the config menu is open: seeded from the committed
        // value on first touch, so poll compares against what the menu shows, and Apply
        // can diff staged vs committed. Cleared on every open (see open_menu).
        auto stage_on(int id) -> bool
        {
            auto it = m_stage_layer_on.find(id);
            if (it != m_stage_layer_on.end())
            {
                return it->second;
            }
            const bool v = is_layer_on(id);
            m_stage_layer_on[id] = v;
            return v;
        }

        // Open the config menu: copy committed state into the staged copies, resolve
        // display names, and relayout to the menu. The map is NOT touched until Apply.
        auto open_menu() -> void
        {
            m_stage_layer_on.clear();
            m_stage_pal = g_track_pal;
            m_stage_relic = g_track_relic;
            m_pal_filter.clear();
            m_pal_query.clear();
            m_pal_page = 0;
            m_active_tab = 0;   // open on the Layers tab
            build_pal_display();
            m_menu_open = true;
            m_panel_relayout = true;
        }

        // Cancel: throw the staged edits away and collapse back to the launcher. The
        // committed state (and the map) is untouched.
        auto cancel_menu() -> void
        {
            m_menu_open = false;
            m_panel_relayout = true;
        }

        // Apply: commit the staged edits in one shot, then let the existing debounced
        // apply path (drain_pending_apply / drain_reveals) do the ONE budgeted map update.
        // This is the whole point of the redesign -- the dense-layer churn happens once,
        // on confirm, not per click.
        auto apply_menu() -> void
        {
            std::vector<int> changed;
            for (auto& kv : m_stage_layer_on)
            {
                if (is_layer_on(kv.first) != kv.second)
                {
                    m_layer_on[kv.first] = kv.second;
                    changed.push_back(kv.first);
                }
            }
            bool replace = false;
            if (m_stage_pal != g_track_pal)
            {
                g_track_pal = m_stage_pal;
                replace = true;
            }
            if (m_stage_relic != g_track_relic)
            {
                g_track_relic = m_stage_relic;
                replace = true;
            }
            save_settings();
            if (replace)
            {
                m_placed = false;   // re-run place_dots with the new Pal / effigy filter
            }
            if (!changed.empty())
            {
                for (int id : changed)
                {
                    m_pending_layers.push_back(id);
                }
                m_apply_pending = true;
                m_apply_at = std::chrono::steady_clock::now();   // no debounce: one confirmed apply
            }
            m_menu_open = false;
            m_panel_relayout = true;
        }

        // The flat-card fill for a menu row (shared by layout render + in-place recolour
        // so the two never drift). Buttons use the amber accent when active; Pick/Chip use
        // a blue highlight when selected, a dim navy otherwise.
        static auto pick_fill(bool is_button, bool sel) -> Engine::FLinearColor_
        {
            if (is_button)
            {
                return sel ? Engine::FLinearColor_{Style::kAccentR, Style::kAccentG, Style::kAccentB, 0.92f}
                           : Engine::FLinearColor_{0.16f, 0.20f, 0.28f, 0.95f};
            }
            return sel ? Engine::FLinearColor_{0.20f, 0.55f, 0.85f, 0.95f}
                       : Engine::FLinearColor_{0.10f, 0.14f, 0.20f, 0.85f};
        }

        // Reflect a STAGED selection change on the existing widgets -- recolour the pick /
        // toggle cards + retext the two headers -- WITHOUT rebuilding the panel. Rebuilding
        // (ClearChildren + ~150 fresh Slate widgets) on every pick crashed the game when
        // clicked repeatedly (Kenny, cycling effigy types). Selection changes never add or
        // remove rows, so an in-place recolour is all that is needed; only structural
        // changes (open / apply / cancel / fold / letter-filter) still relayout.
        auto update_selection_visuals() -> void
        {
            if (!panel_live())
            {
                return;
            }
            std::vector<std::wstring> pal_list;
            bool have_pal_list = false;
            for (auto& row : m_panel_rows)
            {
                if (!row.card)
                {
                    continue;
                }
                const int id = row.layer_id;
                if (is_relic_pick_id(id))
                {
                    const bool sel = (id == kRelicAll) ? (m_stage_relic < 0)
                                                       : ((id - kRelicPickBase) == m_stage_relic);
                    Engine::ParamsSetColorAndOpacity c{pick_fill(false, sel)};
                    Engine::call(row.card, L"SetColorAndOpacity", c);
                }
                else if (is_pal_pick_id(id) && id >= kPalPickBase)
                {
                    if (!have_pal_list)
                    {
                        pal_list = filtered_species();
                        have_pal_list = true;
                    }
                    const size_t idx = static_cast<size_t>(id - kPalPickBase);
                    const bool sel = (idx < pal_list.size() && pal_list[idx] == m_stage_pal);
                    Engine::ParamsSetColorAndOpacity c{pick_fill(false, sel)};
                    Engine::call(row.card, L"SetColorAndOpacity", c);
                }
                else if (is_menu_ctrl_id(id))
                {
                    // buttons + letter chips: nothing to recolour on a selection change
                }
                else
                {
                    // a real layer-toggle pill: reflect the staged on/off
                    Style::make_pill_bg(row.card, stage_on(id));
                }
            }
            if (m_relic_name_lbl)
            {
                m_relic_label = (m_stage_relic < 0)
                                    ? std::wstring(L"Lifmunk Effigy: All")
                                    : (L"Lifmunk Effigy: " + std::wstring(Data::kRelicTypeName[m_stage_relic]));
                Engine::ParamsSetText st{FText(m_relic_label.c_str())};
                Engine::call(m_relic_name_lbl, L"SetText", st);
            }
            if (m_pal_name_lbl)
            {
                m_pal_label = m_stage_pal.empty() ? std::wstring(L"Pal: none")
                                                  : (L"Pal: " + display_name(m_stage_pal));
                Engine::ParamsSetText st{FText(m_pal_label.c_str())};
                Engine::call(m_pal_name_lbl, L"SetText", st);
            }
        }

        // The trackable species matching the tapped search / filter, sorted by DISPLAY
        // name (so the list reads A-Z by the name Kenny sees, not the internal enum).
        // Layout AND handle_pal_pick both call this, so a picked row's index maps back
        // to the same species. One tapped letter = names STARTING with it (the old letter
        // filter); two or more = names CONTAINING them anywhere ("noct" finds every Noct
        // variant), the ones that start with it first. Filter "*" or empty = all.
        auto filtered_species() const -> std::vector<std::wstring>
        {
            // Each species' display name is looked up ONCE, then sorted by that key: the
            // comparator used to call display_name (a map find + wstring copy, and a
            // lowercase pass on the search path) on every comparison, several times per
            // Pal-tab click on the game thread.
            struct Hit
            {
                bool prefix;          // search: name starts with the query (listed first)
                std::wstring name;    // display name the list is sorted by
                const std::wstring* species;
            };
            std::vector<Hit> hits;
            hits.reserve(m_pal_species.size());
            if (!m_pal_query.empty())
            {
                for (const auto& s : m_pal_species)
                {
                    std::wstring disp = display_name(s);
                    std::wstring low = disp;
                    for (auto& ch : low)
                    {
                        ch = static_cast<wchar_t>(std::towlower(ch));
                    }
                    size_t at = low.find(m_pal_query);
                    if (at != 0 && m_pal_query.size() > 1)
                    {
                        // Also match the code id ("mimicdog" finds Mimog), so a Pal is
                        // findable by either name (Kenny: the in-game and code names differ).
                        std::wstring id = s;
                        for (auto& ch : id)
                        {
                            ch = static_cast<wchar_t>(std::towlower(ch));
                        }
                        const size_t at_id = id.find(m_pal_query);
                        if (at == std::wstring::npos || (at_id == 0))
                        {
                            at = at_id;
                        }
                    }
                    if (at == 0 || (at != std::wstring::npos && m_pal_query.size() > 1))
                    {
                        hits.push_back({at == 0, std::move(disp), &s});
                    }
                }
            }
            else
            {
                for (const auto& s : m_pal_species)
                {
                    std::wstring disp = display_name(s);
                    if (!m_pal_filter.empty() && m_pal_filter != L"*")
                    {
                        wchar_t first = disp.empty() ? L'?' : disp[0];
                        if (first >= L'a' && first <= L'z')
                        {
                            first = static_cast<wchar_t>(first - 32);   // uppercase
                        }
                        if (std::wstring(1, first) != m_pal_filter)
                        {
                            continue;
                        }
                    }
                    hits.push_back({true, std::move(disp), &s});
                }
            }
            std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
                if (a.prefix != b.prefix)
                {
                    return a.prefix;   // prefix matches first
                }
                return a.name < b.name;
            });
            std::vector<std::wstring> out;
            out.reserve(hits.size());
            for (const auto& h : hits)
            {
                out.push_back(*h.species);
            }
            return out;
        }

        // Route a species pick. Edits the STAGED tracked Pal only -- the map changes on
        // Apply, not here. Returns true if the id was a Pal-pick id.
        auto handle_pal_pick(int id) -> bool
        {
            if (!is_pal_pick_id(id))
            {
                return false;
            }
            if (id >= kPalPickBase)
            {
                const auto list = filtered_species();
                const size_t sel = static_cast<size_t>(id - kPalPickBase);
                if (sel < list.size())
                {
                    m_stage_pal = list[sel];
                    m_stage_layer_on[kPalSpeciesLayer] = true;   // stage the layer on so Apply shows it
                }
            }
            return true;
        }

        // Route an effigy relic-type pick. Edits the STAGED filter only; the map changes
        // on Apply. Returns true if id was a relic-picker id.
        auto handle_relic_pick(int id) -> bool
        {
            if (!is_relic_pick_id(id))
            {
                return false;
            }
            if (id == kRelicAll)
            {
                m_stage_relic = -1;
            }
            else
            {
                const int t = id - kRelicPickBase;
                if (relic_type_placed(t))
                {
                    m_stage_relic = t;
                }
            }
            m_stage_layer_on[kEffigyLayer] = true;   // stage effigies on so Apply shows the pick
            return true;
        }

        // Route a config-menu control (launcher / Apply / Cancel / A-Z letter filter).
        // Returns true if the id was a menu-control id.
        auto handle_menu_ctrl(int id) -> bool
        {
            if (!is_menu_ctrl_id(id))
            {
                return false;
            }
            if (id == kMenuOpen)
            {
                open_menu();
            }
            else if (id == kMenuApply)
            {
                apply_menu();
            }
            else if (id == kMenuCancel)
            {
                cancel_menu();
            }
            else if (id >= kTabBase && id < kTabBase + 3)
            {
                // Switch config-modal tab. Changes the row SET, so relayout (poll_panel
                // returns right after, since this destroys the widgets it is iterating).
                m_active_tab = id - kTabBase;
                m_pal_filter.clear();   // a fresh tab starts with no letter filter / search
                m_pal_query.clear();
                m_pal_page = 0;
                m_panel_relayout = true;
            }
            // Every Pal-tab control below relayouts (ClearChildren + ~50 new Slate widgets)
            // ONLY when it changes what the list shows -- a dead click rebuilding the card is
            // the repeated-rebuild pattern update_selection_visuals exists to avoid.
            else if (id == kLetterAll)
            {
                if (!m_pal_filter.empty() || !m_pal_query.empty() || m_pal_page != 0)
                {
                    m_pal_filter.clear();
                    m_pal_query.clear();
                    m_pal_page = 0;
                    m_panel_relayout = true;
                }
            }
            else if (id == kPalShowAll)
            {
                if (!m_pal_query.empty() || m_pal_filter != L"*" || m_pal_page != 0)
                {
                    m_pal_query.clear();
                    m_pal_filter = L"*";
                    m_pal_page = 0;
                    m_panel_relayout = true;
                }
            }
            else if (id == kPalBackspace)
            {
                if (!m_pal_query.empty())
                {
                    m_pal_query.pop_back();
                    m_pal_page = 0;
                    m_panel_relayout = true;
                }
            }
            else if (id >= kLetterBase && id < kLetterBase + 26)
            {
                // On-screen search: each tapped letter appends (the first one lists that
                // letter, like the old filter; more narrow it). Not the keyboard -- UE4SS
                // key hooks only watch, so typed letters would also hit the game (M closes
                // the map).
                if (m_pal_query.size() < 24)   // at the cap a tap changes nothing: no rebuild
                {
                    m_pal_query.push_back(static_cast<wchar_t>(L'a' + (id - kLetterBase)));
                    m_pal_filter.clear();
                    m_pal_page = 0;
                    m_panel_relayout = true;
                }
            }
            else if (id == kPalPrev)
            {
                if (m_pal_page > 0)
                {
                    --m_pal_page;
                    m_panel_relayout = true;
                }
            }
            else if (id == kPalNext)
            {
                const size_t n = filtered_species().size();
                const size_t pages = n == 0 ? 1 : (n + kPalListMax - 1) / kPalListMax;
                if (m_pal_page + 1 < pages)
                {
                    ++m_pal_page;
                    m_panel_relayout = true;
                }
            }
            // kPalPageInfo: an inert label -- consumed, nothing to do.
            return true;
        }

        // Live census of the two spawner DataTables -- the go/no-go for the Pal-species
        // and merchant layers, the same instrument-first move that settled the POI gate
        // (#7). Reads the tables the game already deserialized: UPalUtility hands back a
        // UDataTable and UE4SS resolves the RowMap offset, so no fragile uasset parsing.
        // Runs inside the minimap frame's SEH guard, so a stray read is swallowed, not a
        // crash. All field offsets are from CXXHeaderDump/Pal.hpp (the row structs at
        // :7730 placement, :8709 wild) -- FName is 8 B but 4-aligned inside the rows.
        auto census_spawners() -> void
        {
            UDataTable* placement = nullptr;
            UDataTable* wild = nullptr;
            if (!spawner_tables(placement, wild))
            {
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] spawner census: tables not loaded (util/PC/table missing)\n"));
                return;
            }

            // wild table: join on the SpawnerName COLUMN (not the row-map key). A spawner
            // can carry several weighted entries, so accumulate all Pal_N/NPC_N per name.
            auto fstr = [](uint8_t* base, size_t off) -> std::wstring {
                return reinterpret_cast<FName*>(base + off)->ToString();
            };
            std::unordered_map<std::wstring, std::wstring> wild_by_name;
            int wild_rows = 0;
            for (auto& kv : wild->GetRowMap())
            {
                uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                ++wild_rows;
                const std::wstring sname = fstr(row, 0x10);   // SpawnerName column
                std::wstring& acc = wild_by_name[sname];
                auto add = [&](size_t pal_off, size_t npc_off) {
                    const std::wstring pal = fstr(row, pal_off);
                    const std::wstring npc = fstr(row, npc_off);
                    if (pal != L"None")
                    {
                        acc += (acc.empty() ? L"" : L",") + pal;
                    }
                    if (npc != L"None")
                    {
                        acc += (acc.empty() ? L"" : L",") + std::wstring(L"NPC:") + npc;
                    }
                };
                add(0x24, 0x2C);   // Pal_1 / NPC_1
                add(0x44, 0x4C);   // Pal_2 / NPC_2
                add(0x64, 0x6C);   // Pal_3 / NPC_3
            }

            // placement table: type histogram + join outcome, plus a sample of rows.
            int counts[9] = {0};
            int placement_rows = 0, joined = 0, with_pal = 0, with_npc = 0, unjoined = 0, sample = 0;
            for (auto& kv : placement->GetRowMap())
            {
                uint8_t* row = kv.Value;
                if (!row)
                {
                    continue;
                }
                ++placement_rows;
                const uint8_t stype = *(row + 0x20);
                if (stype < 9)
                {
                    ++counts[stype];
                }
                const std::wstring sname = fstr(row, 0x18);   // SpawnerName column
                const double x = *reinterpret_cast<double*>(row + 0x28);
                const double y = *reinterpret_cast<double*>(row + 0x30);
                auto it = wild_by_name.find(sname);
                const bool has = (it != wild_by_name.end());
                if (has)
                {
                    ++joined;
                    (it->second.find(L"NPC:") != std::wstring::npos) ? ++with_npc : ++with_pal;
                }
                else
                {
                    ++unjoined;
                }
                if (sample < 24)
                {
                    ++sample;
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone]   place[{:>3}] t={} '{}' @({:.0f},{:.0f}) -> {}\n"), placement_rows,
                        stype, sname.c_str(), x, y, (has ? it->second : std::wstring(L"(no wild row)")).c_str());
                }
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] spawner census: placement={} rows, wild={} rows; joined={} (pal={} npc={}) "
                    "unjoined={}\n"),
                placement_rows, wild_rows, joined, with_pal, with_npc, unjoined);
            Output::send<LogLevel::Default>(
                STR("[Lodestone] placement type histogram: Common={} Rare={} FieldBoss={} RandDunBoss={} "
                    "ImprisBoss={} TowerBoss={} RaidBoss={} RaidServant={} Predator={}\n"),
                counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], counts[6], counts[7], counts[8]);

            // Dungeons are NOT location points (#7 census: DungeonPortal=0), so probe the
            // two live sources for a "Dungeon" POI layer (Kenny asked). (a) the placed
            // entrance-marker actors via FindAllOf (streaming-gated -> may be partial),
            // (b) the subsystem's persistent MarkerPointDataMap (TMap<FGuid,
            // FPalDungeonMarkerPointData> @0x88, Pal.hpp:21271; complete if reachable).
            // Approx map count = the TSparseArray ArrayNum at +0x08 of the map property.
            {
                std::vector<UObject*> dmark, dent;
                UObjectGlobals::FindAllOf(STR("PalDungeonPointMarker"), dmark);
                UObjectGlobals::FindAllOf(STR("PalDungeonEntrance"), dent);
                int dloc = 0;
                for (auto* m : dmark)
                {
                    double x = 0, y = 0, z = 0;
                    if (m && Engine::actor_location(m, x, y, z) && (x != 0.0 || y != 0.0))
                    {
                        ++dloc;
                    }
                }
                int map_num = -1;
                if (auto* sub = UObjectGlobals::FindFirstOf(STR("PalDungeonWorldSubsystem")))
                {
                    if (auto* mp = sub->GetValuePtrByPropertyNameInChain<uint8_t>(STR("MarkerPointDataMap")))
                    {
                        map_num = *reinterpret_cast<const int32_t*>(mp + 0x08);
                    }
                }
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] dungeon census: {} PalDungeonPointMarker ({} located), {} "
                        "PalDungeonEntrance, MarkerPointDataMap~={}\n"),
                    dmark.size(), dloc, dent.size(), map_num);
            }
        }

        // Where the player is, and what the nearest node of every layer is.
        //
        // This exists because the game's in-game map coordinates CANNOT be converted
        // to world coordinates from the reflection dump -- the conversion is blueprint
        // math and nothing in the 2,958 headers exposes it. So a report like "I found
        // quartz at map (214,-131)" cannot be checked against our data by arithmetic;
        // any formula for it is a guess. Reading the player's real world position
        // turns that guess into a measurement, and doubles as the groundwork for the
        // nearest-readout and compass work.
        //
        // The log lines are Debug-only; the nearest recompute and the panel refresh
        // below are not -- they are what keeps the distance column current on a reopen.
        auto log_player_context() -> void
        {
            double px = 0, py = 0, pz = 0;
            if (!player_pos(px, py, pz))
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] player probe: no player position\n"));
                return;
            }
            compute_nearest(px, py, pz);
            if (m_track_kind != TrackSpawn)
            {
                overlay_tracked_pal(px, py);   // a real one, not the nearest spawn-point dot
            }
            if (g_debug)
            {
                Output::send<LogLevel::Default>(STR("[Lodestone] player at world ({:.0f}, {:.0f}, {:.0f})\n"), px,
                                                py, pz);
                // Log the closest few, closest layer first: whatever you are standing on
                // should be at the top with a small distance. This is the panel readout's
                // own check -- if a row disagrees with this line, the panel is wrong.
                // Do NOT name this `near`: <Windows.h> still defines near/far as empty
                // macros (the 16-bit segment keywords), so `near.emplace_back(...)`
                // silently becomes `.emplace_back(...)` and MSVC blames std::sort.
                // Same family as the NOMINMAX trap.
                std::vector<std::pair<double, int>> closest;
                closest.reserve(m_nearest.size());
                for (const auto& [id, n] : m_nearest)
                {
                    closest.emplace_back(n.dist_uu, id);
                }
                std::sort(closest.begin(), closest.end(),
                          [](const auto& a, const auto& b) { return a.first < b.first; });
                for (size_t i = 0; i < closest.size() && i < 6; ++i)
                {
                    Output::send<LogLevel::Default>(STR("[Lodestone]   nearest {:<12} {:>9.0f}u {}\n"),
                                                    layer_key(closest[i].second), closest[i].first,
                                                    compass_8(m_nearest[closest[i].second].bearing_deg));
                }
            }
            // On a reopen the panel already exists and is not rebuilt, so nothing else
            // would push the new numbers into it. (On the first open the rows do not
            // exist yet and this is a no-op; layout_panel refreshes once it builds
            // them.)
            refresh_nearest();
        }

        // The nearest UNCOLLECTED, currently-placed node of every layer.
        //
        // Reads the dot pool rather than Data::kLayers, which buys three things the
        // static tables cannot: the live layers (fast travel / towers / sealed realms
        // / eggs) have no static data at all; collected effigies and notes drop out
        // via base_hidden, so the readout means "nearest one you still need"; and
        // off-map points are already filtered. Cost is one pass over ~7.6k dots on
        // map open, next to a ~140ms placement -- not worth a spatial index.
        auto compute_nearest(double px, double py, double pz) -> void
        {
            m_nearest.clear();
            m_have_player = false;
            if (!m_calibration)
            {
                return;
            }
            // Bearing is taken in CANVAS space, not world space, so it always agrees
            // with the map the player is looking at: the projection may swap axes, and
            // then "north" in world coords is not up on screen. Canvas +y is down
            // (UMG), hence the negation.
            const auto pc = m_calibration->transform.apply(px, py);
            const auto bearing = [&](double wx, double wy) -> double {
                const auto q = m_calibration->transform.apply(wx, wy);
                const double deg = std::atan2(q.x - pc.x, -(q.y - pc.y)) * 180.0 / 3.14159265358979323846;
                return deg < 0.0 ? deg + 360.0 : deg;
            };
            const size_t placed = std::min(m_emit_cursor, m_dots.size());
            for (size_t i = 0; i < placed; ++i)
            {
                const Dot& d = m_dots[i];
                if (d.base_hidden || d.backing)
                {
                    continue;   // collected, or a note's pin disc (its icon dot is the marker)
                }
                const double dx = d.wx - px;
                const double dy = d.wy - py;
                const double dist = std::sqrt(dx * dx + dy * dy);
                auto it = m_nearest.find(d.layer_id);
                if (it != m_nearest.end() && it->second.dist_uu <= dist)
                {
                    continue;
                }
                Nearest nn{dist, bearing(d.wx, d.wy), d.wx, d.wy, d.icon, d.color};
                if (d.layer_id == kEffigyLayer)
                {
                    nn.has_z = effigy_z(d.wx, d.wy, nn.wz);
                }
                m_nearest[d.layer_id] = nn;
            }
            // Inside a dungeon: the pool has no underground points (place_dots), so take the
            // nearest one in here with the player. It replaces a pick on the surface above.
            if (pz < WorldItems::kUndergroundZ)
            {
                constexpr double kInHere = 30000.0;   // 300 m
                for (size_t l = 0; l < std::size(Data::kLayers); ++l)
                {
                    const auto& layer = Data::kLayers[l];
                    const int id = static_cast<int>(l);
                    if (!is_layer_on(id))
                    {
                        continue;
                    }
                    double best = kInHere;
                    size_t hit = layer.count;
                    for (size_t i = 0; i < layer.count; ++i)
                    {
                        const int32_t z = Data::kLayerZ[l].z[i];
                        if (!WorldItems::underground(z) || !WorldItems::reachable(z, pz))
                        {
                            continue;
                        }
                        const double dx = layer.points[i].x - px, dy = layer.points[i].y - py, dz = z - pz;
                        const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                        if (dist < best)
                        {
                            best = dist;
                            hit = i;
                        }
                    }
                    if (hit < layer.count)
                    {
                        const double wx = layer.points[hit].x, wy = layer.points[hit].y;
                        m_nearest[id] = Nearest{best,
                                                bearing(wx, wy),
                                                wx,
                                                wy,
                                                layer.icon,
                                                {Style::srgb8(layer.r), Style::srgb8(layer.g), Style::srgb8(layer.b),
                                                 layer.a / 255.0f},
                                                static_cast<double>(Data::kLayerZ[l].z[hit]),
                                                true};
                    }
                }
            }
            m_have_player = true;
        }

        // Put the live tracker's target (see TrackKind) in m_nearest, over the nearest
        // spawn-point dot compute_nearest found.
        auto overlay_tracked_pal(double px, double py) -> void
        {
            const auto it = m_live_nearest.find(kPalSpeciesLayer);
            if (it == m_live_nearest.end())
            {
                return;   // not scanned yet: keep the pool's pick
            }
            const LiveNearest& t = it->second;
            if (!t.valid || !is_layer_on(kPalSpeciesLayer))
            {
                m_nearest.erase(kPalSpeciesLayer);
                return;
            }
            double deg = 0.0;   // canvas-space bearing, as in compute_nearest
            if (m_calibration)
            {
                const auto pc = m_calibration->transform.apply(px, py);
                const auto q = m_calibration->transform.apply(t.wx, t.wy);
                deg = std::atan2(q.x - pc.x, -(q.y - pc.y)) * 180.0 / 3.14159265358979323846;
                if (deg < 0.0)
                {
                    deg += 360.0;
                }
            }
            m_nearest[kPalSpeciesLayer] = Nearest{std::hypot(t.wx - px, t.wy - py), deg,  t.wx,     t.wy,
                                                  track_pal_icon(),                 kPalColor, t.wz, t.has_z};
        }

        static auto compass_8(double deg) -> const wchar_t*
        {
            static constexpr const wchar_t* kNames[] = {L"N", L"NE", L"E", L"SE", L"S", L"SW", L"W", L"NW"};
            return kNames[static_cast<size_t>(std::lround(deg / 45.0)) & 7u];
        }

        // Layer id -> display key, for logging. kLayers is indexed by id; the extra
        // layers (1000+) are not, hence the table.
        static auto layer_key(int id) -> const wchar_t*
        {
            if (id >= 0 && static_cast<size_t>(id) < std::size(Data::kLayers))
            {
                return Data::kLayers[id].key;
            }
            for (const auto& e : kExtraLayers)
            {
                if (e.id == id)
                {
                    return e.key;
                }
            }
            return L"?";
        }

        // "340m NE" / "1.2km SW" -- metres because 1 unreal unit is 1 cm.
        static auto nearest_text(const Nearest& n) -> std::wstring
        {
            const double m = n.dist_uu / 100.0;
            wchar_t buf[32];
            if (m >= 1000.0)
            {
                std::swprintf(buf, std::size(buf), L"%.1fkm %s", m / 1000.0, compass_8(n.bearing_deg));
            }
            else
            {
                std::swprintf(buf, std::size(buf), L"%.0fm %s", m, compass_8(n.bearing_deg));
            }
            return buf;
        }

        // The PalPlayerController. Deliberately NOT cached across frames: a stale
        // pointer to a freed controller access-violates on world teardown (the crash on
        // leaving a server), whereas FindFirstOf just returns null there and the minimap
        // bails safely. The perf win is the throttled HUD FindAllOf, not this.
        auto player_controller() -> UObject*
        {
            return UObjectGlobals::FindFirstOf(STR("PalPlayerController"));
        }

        // World context for a reflected call: the controller the game thread last validated
        // (published_pc: slot-checked, never walks), else -- before the first publish -- the
        // FindFirstOf walk. A map open used to make 5-8 of those walks, one per helper that
        // wanted a controller (player position, spawner tables, collected flags, unlocked
        // fast travel, schematic flags), each a full object-array walk.
        auto world_pc() -> UObject*
        {
            if (UObject* pc = published_pc())
            {
                return pc;
            }
            return player_controller();
        }

        // Player world position, or false when there is no player to ask (title
        // screen, loading). Shared by the nearest readout and the compass, which want
        // it at different moments: one on map open, one on a timer with the map shut.
        auto player_pos(double& px, double& py, double& pz) -> bool
        {
            UObject* pc = world_pc();
            if (!pc)
            {
                return false;
            }
            Engine::ParamsGetPawn gp{};
            if (!Engine::call(pc, L"K2_GetPawn", gp) || !gp.ReturnValue)
            {
                return false;
            }
            return Engine::actor_location(gp.ReturnValue, px, py, pz);
        }

        // No pawn resolvable (title, loading, or a full world teardown). Belt-and-
        // suspenders drop of every cached game-side UObject: the primary crash defence is
        // slot_live() gating each cached-HUD write (that catches a HUD rebuild while the
        // world/pawn is still alive -- map close, fast-travel -- which this does NOT),
        // but a clean pawn-gone still means the world went, so drop here too. Delegates
        // to the same drop helpers the slot_live gates use so there is one field list.
        auto invalidate_world_caches() -> void
        {
            drop_compass_caches();
            drop_minimap_caches(/*world_gone=*/true);
            m_hud_root = nullptr;   // force hud_root() to re-walk for the fresh HUD
            m_next_hud_walk = {};   // ...now, not when the once-a-minute re-confirm comes due
            m_hud_root_idx = -1;
            m_hud_owner = nullptr;
            m_hud_owner_idx = -1;
            m_pc_pub.store(nullptr);   // the update thread must not borrow a controller we just lost
            m_pc_pub_idx.store(-1);
            m_local_pawn = nullptr;
            for (auto& cache : m_poi_cache)
            {
                cache.clear();   // the next world registers its own points
            }
            {
                std::lock_guard<std::mutex> lock(m_find_mx);
                for (auto& pre : m_pub_poi)
                {
                    pre.clear();
                }
            }
            {
                std::lock_guard<std::mutex> lock(m_live_mx);
                for (bool& walked : m_live_cands_walked)
                {
                    walked = false;   // lists hold the old world's actors: walk afresh
                }
            }
        }

        // A player controller the update thread may use as world context: the one the game
        // thread last validated, provided it is still alive in its object-array slot. Never
        // walks; returns null when there is nothing safe to hand out.
        auto published_pc() -> UObject*
        {
            UObject* pc = m_pc_pub.load();
            const int32_t idx = m_pc_pub_idx.load();
            return slot_live(pc, idx) ? pc : nullptr;
        }

        // Position AND facing for the per-frame minimap, with NO object-array walk in
        // the common path: resolve the controller via GetOwningPlayer on the cached
        // HUD canvas (see below), then one K2_GetPawn and read both location and
        // rotation off the pawn. Calling player_pos + player_yaw used to do two full
        // FindFirstOf walks per frame; even one walk/frame was the minimap's lag.
        // has_yaw is false when position succeeded but the rotation read did not.
        // out_speed (optional) is filled with horizontal ground speed in uu/s from the
        // pawn's GetVelocity, or left at -1 (sentinel) if the read fails so the caller
        // can fall back to a position-delta estimate.
        auto player_pose(double& px, double& py, double& pz, double& yaw, bool& has_yaw,
                         double* out_speed = nullptr) -> bool
        {
            has_yaw = false;
            if (out_speed)
            {
                *out_speed = -1.0;
            }
            // The killer measured by the perf instrument: resolving the controller is a
            // FindFirstOf/GetOwningPlayer that ends up walking Palworld's huge object
            // array (~20 ms EACH). GetOwningPlayer off the canvas returns null on this
            // build, so player_pose was falling back to FindFirstOf EVERY frame -> ~28 ms
            // ticks. Cache the PC and reuse it: a cached PC is validated cheaply by the
            // K2_GetPawn below (a reflected call, not a walk); only re-resolve when that
            // fails (world change). A dangling cached PC during teardown AVs into the
            // minimap_frame SEH guard, and the rebuild-reset clears the cache.
            UObject* pc = live_mm_pc();
            Engine::ParamsGetPawn gp{};
            if (!pc || !Engine::call(pc, L"K2_GetPawn", gp) || !gp.ReturnValue)
            {
                bool via_owning = false;
                pc = nullptr;
                if (m_minimap_canvas)
                {
                    Engine::ParamsGetOwningPlayer op{};
                    if (Engine::call(m_minimap_canvas, L"GetOwningPlayer", op) && op.ReturnValue)
                    {
                        pc = op.ReturnValue;
                        via_owning = true;
                    }
                }
                if (!pc)
                {
                    // FindFirstOf fallback: a full object-array walk, meant to happen once
                    // per cache miss. Counted, because a cache that keeps missing would
                    // put this walk back on the game thread.
                    PerfMax<long long> perf{m_perf_pc_max_us};
                    ++m_perf_pc_n;
                    pc = player_controller();
                }
                m_mm_pc = pc;
                m_mm_pc_idx = pc ? pc->GetInternalIndex() : -1;
                if (pc && !m_mm_pc_logged)
                {
                    m_mm_pc_logged = true;
                    Output::send<LogLevel::Default>(STR("[Lodestone] minimap PC resolved via {}\n"),
                                                    via_owning ? STR("GetOwningPlayer") : STR("FindFirstOf"));
                }
                if (!pc || !Engine::call(pc, L"K2_GetPawn", gp) || !gp.ReturnValue)
                {
                    // No controller/pawn resolvable even after a fresh FindFirstOf -- the
                    // world is gone or not yet up. Drop every stale UObject cache NOW so
                    // no later tick this frame writes to a freed-then-reused slot.
                    invalidate_world_caches();
                    return false;
                }
            }
            if (!Engine::actor_location(gp.ReturnValue, px, py, pz))
            {
                return false;
            }
            // Controller and pawn both answered: publish it for the update thread.
            m_pc_pub_idx.store(pc->GetInternalIndex());
            m_pc_pub.store(pc);
            m_local_pawn = gp.ReturnValue;   // only ever compared, never dereferenced
            // Heading = where the player is LOOKING (the controller's view yaw), NOT
            // where the pawn faces. In third-person the pawn lags the camera, so the
            // pawn's K2_GetActorRotation read as "the map doesn't respond to the camera"
            // (Kenny). GetControlRotation is on the controller, returns an FRotator like
            // K2_GetActorRotation, so the same param struct fits. If it ever fails the
            // arrow just holds (has_yaw stays false).
            Engine::ParamsGetActorRotation gr{};
            if (Engine::call(pc, L"GetControlRotation", gr))
            {
                yaw = gr.ReturnValue.Yaw;
                has_yaw = true;
            }
            else
            {
                // GetControlRotation can start failing after a world transition (the
                // cached controller went stale) -- which left the compass yaw-less and
                // dead mid-session. Fall back to the pawn's facing so the strip stays
                // alive (slightly laggy vs the free camera), and drop the PC cache so the
                // next frame re-resolves a fresh controller.
                Engine::ParamsGetActorRotation pr{};
                if (Engine::call(gp.ReturnValue, L"K2_GetActorRotation", pr))
                {
                    yaw = pr.ReturnValue.Yaw;
                    has_yaw = true;
                }
                m_mm_pc = nullptr;
            }
            // True ground speed off the movement component (accurate, no teleport/dt
            // spikes). Horizontal magnitude only -- vertical (falling/gliding descent)
            // should not widen the minimap. Left at -1 if GetVelocity is unavailable.
            if (out_speed)
            {
                Engine::ParamsGetVelocity gv{};
                if (Engine::call(gp.ReturnValue, L"GetVelocity", gv))
                {
                    *out_speed = std::hypot(gv.ReturnValue.X, gv.ReturnValue.Y);
                }
            }
            return true;
        }

        auto place_dots() -> void
        {
            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            if (!image_class || !m_calibration)
            {
                return;
            }
            m_emit_cursor = 0;
            m_layer_ranges.clear();
            // The effigy/note index list is rebuilt below with the pool. Kept across a
            // re-place (Apply with a Track Pal / effigy-type change) it held indices into the
            // OLD layout, so refresh_collected hid whatever ore/chest dot now sat there.
            m_guid_dots.clear();
            m_ranges_ok = true;
            size_t placed = 0;
            const auto t0 = std::chrono::steady_clock::now();
            int layer_index = 0;
            for (const auto& layer : Data::kLayers)
            {
                const int this_layer = layer_index++;
                // Create dots ONLY for layers that are on. Creating all ~12k dots for
                // every layer (the ore fields are thousands each) balloons the widget
                // count in one canvas, and on a server the map body is rebuilt constantly
                // (flying = streaming), re-creating the whole pool until Slate crashes --
                // even with nothing toggled (Kenny). Bounding the pool to the on-set (a
                // handful of layers, ~1-2k dots) is the fix. Toggling a currently-off
                // layer ON has no dots to show, so poll_panel forces a re-place then.
                if (!is_layer_on(this_layer))
                {
                    continue;
                }
                const Engine::FLinearColor_ color{Style::srgb8(layer.r), Style::srgb8(layer.g),
                                                  Style::srgb8(layer.b), layer.a / 255.0f};
                for (size_t i = 0; i < layer.count; ++i)
                {
                    if (WorldItems::underground(Data::kLayerZ[this_layer].z[i]))
                    {
                        continue;   // inside a dungeon: a pin here would point at nothing
                    }
                    const auto pos = project(layer.points[i].x, layer.points[i].y);
                    if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                    {
                        continue;
                    }
                    if (emit_dot(image_class, pos,
                                 {static_cast<double>(layer.points[i].x), static_cast<double>(layer.points[i].y)},
                                 color, layer.icon, kLayerDotPx, !chest_gone(this_layer, i),
                                 this_layer) != SIZE_MAX)
                    {
                        ++placed;
                    }
                }
            }
            // Phase stamps for the breakdown in the "dots placed" line below: where a slow
            // map open actually spends its time (dot creation vs object scans vs paint).
            const auto t_static = std::chrono::steady_clock::now();
            // effigies & notes, filtered by the live collected set
            std::unordered_set<std::wstring> collected;
            const bool have_flags = Collected::gather(collected, world_pc());
            const auto t_flags = std::chrono::steady_clock::now();
            // one-shot diagnostic (Debug=1): reveals the obtain-flag key format vs our GUIDs
            if (g_debug && !m_flag_probe_done)
            {
                m_flag_probe_done = true;
                std::wstring samples;
                int n = 0;
                for (const auto& k : collected)
                {
                    samples += k;
                    samples += L' ';
                    if (++n >= 4)
                    {
                        break;
                    }
                }
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] gathered {} obtained keys; samples: {}\n"), collected.size(),
                    samples);
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] our eff[0]={} note[0]={}\n"),
                    Collected::guid_key(Data::kEffigies[0].guid), std::wstring(Data::kNotes[0].row));
            }
            size_t hidden = 0;
            // Generic collectable placement: key_fn(i) yields the obtained-set key
            // (instance GUID for effigies, NoteRowName for notes).
            // backing != nullptr draws a coloured disc UNDER the icon (a "map pin" halo
            // so item art pops on any biome) -- both the backing and the icon share the
            // collect key so they hide together. backing_size is the disc diameter.
            auto place_collectables = [&](size_t count, auto coord_fn, auto key_fn,
                                          const Engine::FLinearColor_& color, const wchar_t* icon,
                                          double base_size, int layer_id,
                                          const std::function<bool(size_t)>& filter_fn = {},
                                          const std::function<const wchar_t*(size_t)>& icon_fn = {},
                                          const Engine::FLinearColor_* backing = nullptr,
                                          double backing_size = 0.0, double backing_border = 0.0,
                                          const Engine::FLinearColor_* backing_border_col = nullptr) -> size_t {
                size_t layer_hidden = 0;
                for (size_t i = 0; i < count; ++i)
                {
                    if (filter_fn && !filter_fn(i))
                    {
                        continue;   // filtered out (e.g. effigy of a non-selected type)
                    }
                    std::wstring key = key_fn(i);
                    const bool is_collected = have_flags && collected.contains(key);
                    if (is_collected)
                    {
                        ++hidden;
                        ++layer_hidden;
                    }
                    const auto xy = coord_fn(i);
                    const auto pos = project(xy.first, xy.second);
                    if (pos.x != pos.x || pos.x < -2000 || pos.x > 6000 || pos.y < -2000 || pos.y > 6000)
                    {
                        continue;
                    }
                    const Project::Vec2 world{static_cast<double>(xy.first), static_cast<double>(xy.second)};
                    // Backing disc first so it sits UNDER the icon (z = emit order).
                    if (backing)
                    {
                        const size_t bidx = emit_dot(image_class, pos, world, *backing, nullptr,
                                                     backing_size, !is_collected, layer_id, backing_border,
                                                     backing_border_col);
                        if (bidx != SIZE_MAX)
                        {
                            m_dots[bidx].backing = true;
                            m_guid_dots.push_back({bidx, key});   // copy: key reused below
                            ++placed;
                        }
                    }
                    // coord_fn yields std::pair<int,int>; the casts are required, not
                    // stylistic -- int -> double inside braces is a narrowing
                    // conversion unless the source is a constant expression.
                    // Per-effigy icon (each relic type is a distinct Pal statue with its own
                    // in-game icon); falls back to the fixed layer icon when no override.
                    const wchar_t* dot_icon = icon_fn ? icon_fn(i) : icon;
                    const size_t idx = emit_dot(image_class, pos, world, color, dot_icon, base_size,
                                                !is_collected, layer_id);
                    if (idx != SIZE_MAX)
                    {
                        m_guid_dots.push_back({idx, std::move(key)});
                        ++placed;
                    }
                }
                return layer_hidden;
            };
            // When a relic type is picked (g_track_relic >= 0), show only that type's
            // effigies (the compass then guides to the nearest of it). -1 = all types.
            const size_t eff_hidden = place_collectables(
                std::size(Data::kEffigies),
                [](size_t i) { return std::pair<int, int>{Data::kEffigies[i].x, Data::kEffigies[i].y}; },
                [](size_t i) { return Collected::guid_key(Data::kEffigies[i].guid); },
                {0.35f, 1.0f, 0.20f, 1.0f}, Data::kEffigyIcon, kCollectDotPx, kEffigyLayer,
                [](size_t i) {
                    return g_track_relic < 0 ||
                           (i < Data::kEffigyTypeCount && Data::kEffigyType[i] == g_track_relic);
                },
                [](size_t i) {
                    // Each effigy shows its own relic-type icon (Lifmunk/Lamball/Pengullet/...).
                    const int t = (i < Data::kEffigyTypeCount) ? Data::kEffigyType[i] : 0;
                    return (t >= 0 && t < Data::kRelicTypeCount) ? Data::kRelicTypeIcon[t]
                                                                 : Data::kEffigyIcon;
                });
            // Notes: the technology-book icon on an AMBER map pin with a dark ring border
            // (was bright magenta -- "way too pink", per Kenny). The disc makes the book
            // pop on any biome (item art can't be tinted); amber is warm, on-brand
            // (tehAon house colour) and not used by another default-on layer, and the ring
            // gives it a crisp coin edge instead of a flat blob.
            static constexpr Engine::FLinearColor_ kNoteBacking{0.94f, 0.66f, 0.24f, 1.0f};
            static constexpr Engine::FLinearColor_ kNoteBorder{0.10f, 0.08f, 0.05f, 1.0f};
            const size_t note_hidden = place_collectables(
                std::size(Data::kNotes),
                [](size_t i) { return std::pair<int, int>{Data::kNotes[i].x, Data::kNotes[i].y}; },
                [](size_t i) { return Collected::fold(Data::kNotes[i].row); },
                {1.0f, 1.0f, 1.0f, 1.0f}, Data::kNoteIcon, 16.0, kNoteLayer, {}, {}, &kNoteBacking, 24.0,
                2.5, &kNoteBorder);
            Output::send<LogLevel::Default>(
                STR("[Lodestone] hidden effigies={}/{} notes={}/{}\n"), eff_hidden,
                std::size(Data::kEffigies), note_hidden, std::size(Data::kNotes));
            recompute_found(collected, have_flags);   // seed the found/total badges
            // Everything above is stable for the session (static layers + collectables);
            // everything BELOW is a live actor scan that goes stale as the world changes
            // (eggs get picked up, towers get unlocked). Mark the boundary so a map reopen
            // re-runs only this tail via refresh_live_layers, not the whole dense pool.
            m_live_begin = m_emit_cursor;
            const auto t_collect = std::chrono::steady_clock::now();
            // live eggs: no static positions (random lottery placement + respawn),
            // so enumerate the PalEgg loot actors currently loaded around the player
            // and place a dot at each. Only covers the streamed-in area near you; the
            // set refreshes whenever the map is reopened from a new location.
            const size_t egg_shown = place_live_eggs(image_class);
            placed += egg_shown;
            Output::send<LogLevel::Default>(STR("[Lodestone] live eggs placed={}\n"), egg_shown);
            placed += place_live_pois(image_class);
            placed += place_tracked_pal(image_class);   // track-one-Pal spawn points
            placed += place_hunt(image_class);   // hunting grounds
            placed += place_nearest_dungeons(image_class);   // nearest cave entrances (Build 1.7)
            placed += place_nearest_schematics(image_class);   // nearest schematic puzzle towers
            placed += place_nearest_lucky(image_class);   // nearest lucky/rare wild Pal (Build B)
            const auto t_live = std::chrono::steady_clock::now();
            // collapse any leftover pooled dots beyond this pass
            for (size_t i = m_emit_cursor; i < m_dots.size(); ++i)
            {
                Engine::ParamsSetVisibility vis{Engine::Vis_Collapsed};
                Engine::call(m_dots[i].widget, L"SetVisibility", vis);
            }
            // Paint every VISIBLE dot before this pass returns, rather than leaving
            // them to the per-tick batch. The batch is why the map used to open as
            // colour squares: at 400/tick a 7.6k pool takes ~19 ticks to cover, and
            // most of that budget went on dots that were toggled off anyway.
            //
            // Doing it inline is affordable here precisely because placement already
            // costs ~140ms -- this is one bounded sweep over the pool on a frame that
            // is already hitching, not a new cost on a smooth one. Only the ~1.1k
            // visible dots are touched; the other ~6.5k stay with the background pass.
            //
            // m_icons_ready is the acquire that publishes m_tex_index from the game
            // thread; without it this pass would race the loader. If icons are not
            // ready yet the batch picks them up later, as it always did.
            const size_t pre_painted =
                (g_icons_enabled && m_icons_ready.load(std::memory_order_acquire))
                    ? paint_pass(SIZE_MAX, true, m_icon_scan_vis)
                    : 0;
            const auto t_end = std::chrono::steady_clock::now();
            const auto span_ms = [](std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b) {
                return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
            };
            Output::send<LogLevel::Default>(
                STR("[Lodestone] {} dots placed, {} collected hidden (pool {}), {} icons painted inline in {}ms "
                    "(static {} + flags {} + collectables {} + live scans {} + paint {})\n"),
                placed, hidden, m_dots.size(), pre_painted, span_ms(t0, t_end), span_ms(t0, t_static),
                span_ms(t_static, t_flags), span_ms(t_flags, t_collect), span_ms(t_collect, t_live),
                span_ms(t_live, t_end));
            m_placed = true;
            m_collapsed = false;

            // Leak check for the doubled-overlay report. Our overlay is a CanvasPanel named
            // Lodestone_Overlay*, so find those DIRECTLY -- the old walk descended each
            // WBP_Map_Body_C via GetChildAt, but a map body is a UUserWidget (no panel
            // children), so it always read 0 and could neither confirm nor deny the leak.
            // Total stays small if ensure_layer_canvas keeps sweeping reused bodies; an
            // unbounded climb across opens is the leak (two overlays paint -> "2 where 1").
            // Debug-only: the count costs a full object-array walk on every map open.
            if (g_debug)
            {
                std::vector<UObject*> canvases;
                UObjectGlobals::FindAllOf(STR("CanvasPanel"), canvases);
                int overlays = 0;
                for (auto* c : canvases)
                {
                    if (c && Engine::widget_name(c).starts_with(L"Lodestone_Overlay"))
                    {
                        ++overlays;
                    }
                }
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] Lodestone_Overlay canvases live: {}\n"), overlays);
            }
        }

        // Re-scan ONLY the live layers on a map reopen. Static + collectable dots (below
        // m_live_begin) are stable for the session, so rewind the emit cursor to there and
        // re-run just the live scans: a collected egg (its actor despawned) drops out, a
        // tower unlocked since the last open is skipped by place_live_pois' IsUnlockMapPoint
        // filter, and the compass follows for free (compute_nearest reads the same pool).
        // Cheap -- the live tail is a few hundred sparse dots, so this avoids both the
        // ~400ms full-replace hitch and the dense-reveal Slate spike. Re-emitted dots are
        // created Collapsed; the caller's refresh_collected -> apply_layer_visibility queues
        // them through drain_reveals like every other reopen reveal.
        auto refresh_live_layers() -> void
        {
            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            if (!image_class || !m_calibration || !m_placed)
            {
                return;
            }
            m_emit_cursor = m_live_begin;
            // Erase the live-layer ranges first so emit_dot rebuilds them contiguously from
            // m_live_begin -- re-emitting into a still-present range trips emit_dot's
            // "layer resumed non-contiguously" guard and disables per-layer ranges pool-wide.
            for (int lid : {kEggLayer, kFastTravelLayer, kTowerLayer, kSealedLayer, kPalSpeciesLayer,
                            kHuntLayer, kDungeonLayer, kBossDungeonLayer, kSchematicLayer, kLuckyLayer})
            {
                m_layer_ranges.erase(lid);
            }
            size_t placed = 0;
            placed += place_live_eggs(image_class);
            placed += place_live_pois(image_class);
            placed += place_tracked_pal(image_class);
            placed += place_hunt(image_class);
            placed += place_nearest_dungeons(image_class);
            placed += place_nearest_schematics(image_class);
            placed += place_nearest_lucky(image_class);
            // A shorter tail than last open (an egg picked up, a tower unlocked) leaves stale
            // dots beyond the new cursor -- collapse them. Everything below m_live_begin (<=
            // m_emit_cursor) is static/collectable and is never touched.
            for (size_t i = m_emit_cursor; i < m_dots.size(); ++i)
            {
                if (m_dots[i].slot)
                {
                    Engine::ParamsSetVisibility vis{Engine::Vis_Collapsed};
                    Engine::call(m_dots[i].widget, L"SetVisibility", vis);
                }
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] live layers re-scanned on reopen: {} placed (tail {}..{})\n"), placed,
                m_live_begin, m_emit_cursor);
        }

        // Visibility = layer toggled on AND not collected. Cheap per-tick-safe
        // diff (only SetVisibility, never re-parent).
        // stage_hide budgets the OFF direction too. A whole dense layer going visible in one
        // frame spiked Slate and crashed the game (RedBerry 1939) -- so a show is always
        // queued. A bulk HIDE hits the SAME cliff: toggling Junk (2757) + Chest (700) off
        // together collapsed ~3400 children in one frame and crashed. So on a real toggle
        // (apply_layers) a hide is queued too. The first-open / reopen sweep
        // (apply_layer_visibility) leaves stage_hide false because every off-layer dot is
        // already collapsed there (created collapsed; on-layers collapsed by
        // collapse_shown_dots before reopen), so an immediate collapse is a no-op, never a
        // bulk relayout -- and keeping shows-only there preserves the fast map-open populate.
        auto apply_dot(size_t idx, bool stage_hide = false) -> bool
        {
            const Dot& d = m_dots[idx];
            const bool show = is_layer_on(d.layer_id) && !d.base_hidden;
            if (show || stage_hide)
            {
                // drain_reveals recomputes desired state per dot at drain time, so a
                // toggle-off before a queued reveal drains just collapses (and vice versa).
                m_reveal_queue.push_back(idx);
            }
            else
            {
                Engine::ParamsSetVisibility vis{Engine::Vis_Collapsed};
                Engine::call(d.widget, L"SetVisibility", vis);
            }
            return show;
        }

        // Apply queued visibility flips a bounded number per frame. See apply_dot for why:
        // changing a whole dense layer's visibility at once spikes Slate and crashed the
        // game -- both on reveal and on bulk hide. Recomputes the desired state per dot at
        // drain time, so the queue self-corrects: a dot toggled on then off before it drains
        // simply collapses. Every drained dot spends budget (a hide is as Slate-heavy as a
        // show), so the per-frame cap bounds churn in BOTH directions.
        auto drain_reveals() -> void
        {
            if (m_reveal_queue.empty())
            {
                return;
            }
            size_t done = 0, i = 0;
            for (; i < m_reveal_queue.size() && done < kRevealBudget; ++i)
            {
                const size_t idx = m_reveal_queue[i];
                if (idx >= m_dots.size())
                {
                    continue;
                }
                const Dot& d = m_dots[idx];
                if (!d.slot)
                {
                    continue;
                }
                const bool show = is_layer_on(d.layer_id) && !d.base_hidden;
                Engine::ParamsSetVisibility vis{show ? Engine::Vis_HitTestInvisible
                                                     : Engine::Vis_Collapsed};
                Engine::call(d.widget, L"SetVisibility", vis);
                ++done;
            }
            m_reveal_queue.erase(m_reveal_queue.begin(), m_reveal_queue.begin() + i);
        }

        // Collapse the dots that are currently shown (the on-layers), bounded by the
        // on-set via m_layer_ranges rather than the whole pool. Used before re-showing
        // the overlay canvas on a map reopen: the dots stay individually visible across a
        // close (only the parent canvas is collapsed), so re-showing the parent would
        // otherwise reveal a dense on-layer all at once -- the RedBerry Slate spike, but
        // on reopen instead of on toggle. Collapsing them first lets the reopen re-stage
        // the reveal through the queue. Falls back to the whole pool if ranges are off.
        auto collapse_shown_dots() -> void
        {
            auto collapse = [](const Dot& d) {
                Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                Engine::call(d.widget, L"SetVisibility", v);
            };
            if (!m_ranges_ok)
            {
                for (const auto& d : m_dots)
                {
                    if (d.slot)
                    {
                        collapse(d);
                    }
                }
                return;
            }
            for (const auto& [id, range] : m_layer_ranges)
            {
                if (!is_layer_on(id))
                {
                    continue;
                }
                const size_t end = std::min(range.second, m_dots.size());
                for (size_t i = range.first; i < end; ++i)
                {
                    if (m_dots[i].slot)
                    {
                        collapse(m_dots[i]);
                    }
                }
            }
        }

        // Re-apply only the layers whose checkbox actually moved.
        //
        // A click used to cost a SetVisibility on every dot in the pool -- ~7.6k
        // ProcessEvent calls to change one layer, and the parity layers roughly double
        // that. Each layer owns a contiguous run, so touch that and nothing else.
        // Falls back to the full sweep if the emit order ever stops being contiguous
        // (see m_layer_ranges) or if a layer somehow has no range.
        auto apply_layers(const std::vector<int>& layer_ids) -> void
        {
            if (!m_ranges_ok)
            {
                apply_layer_visibility();
                return;
            }
            size_t touched = 0;
            for (int id : layer_ids)
            {
                auto it = m_layer_ranges.find(id);
                if (it == m_layer_ranges.end())
                {
                    continue;   // layer has no dots placed (e.g. no live POIs this open)
                }
                const size_t end = std::min(it->second.second, m_dots.size());
                for (size_t i = it->second.first; i < end; ++i)
                {
                    if (m_dots[i].slot)
                    {
                        apply_dot(i, /*stage_hide=*/true);   // budget the OFF churn too
                        ++touched;
                    }
                }
            }
            log_visible_layers(touched, true);
        }

        auto apply_layer_visibility() -> void
        {
            size_t shown = 0;
            for (size_t i = 0; i < m_dots.size(); ++i)
            {
                if (!m_dots[i].slot)
                {
                    continue;
                }
                shown += apply_dot(i) ? 1 : 0;
            }
            log_visible_layers(shown, false);
        }

        // "dots placed" counts every dot CREATED (all layers, on or off), so it says
        // nothing about what you actually see. This does. If it disagrees with the
        // panel's checkboxes, layer state and widget state have drifted.
        //
        // Shared by both paths on purpose: a fast path that reported differently from
        // the slow one would hide exactly the drift this line exists to catch. `partial`
        // says whether the count is the whole pool or just the layers re-applied, so a
        // range-path number is never mistaken for a pool-wide total.
        //
        // Logged on change rather than on a budget. A budget runs out exactly when a bug
        // shows up hours into a session -- that already cost one round-trip, where the
        // last six lines predated the report and the interesting toggles logged nothing
        // at all. On-change is self rate-limiting and always shows the current truth.
        auto log_visible_layers(size_t shown, bool partial) -> void
        {
            std::wstring on;
            for (int i = 0; i < static_cast<int>(std::size(Data::kLayers)); ++i)
            {
                if (is_layer_on(i))
                {
                    on += Data::kLayers[i].key;
                    on += L' ';
                }
            }
            // the collectable and live-POI layers are not in kLayers, so name them
            // too or toggling them looks like nothing happened
            for (const auto& e : kExtraLayers)
            {
                if (is_layer_on(e.id))
                {
                    on += e.key;
                    on += L' ';
                }
            }
            if (on != m_last_vis_log)
            {
                m_last_vis_log = on;
                if (partial)
                {
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] re-applied {} dots in the changed layer(s) (pool {}); layers on: {}\n"),
                        shown, m_dots.size(), on.empty() ? std::wstring(L"(none)") : on);
                }
                else
                {
                    Output::send<LogLevel::Default>(STR("[Lodestone] visible {}/{} dots; layers on: {}\n"),
                                                    shown, m_dots.size(),
                                                    on.empty() ? std::wstring(L"(none)") : on);
                }
            }
        }

        // Collected state while the map is CLOSED. The compass and minimap read each
        // collectable's base_hidden flag out of the dot pool, and that flag was only ever
        // refreshed when the map was (re)opened -- so a just-collected effigy stayed on the
        // compass until the map was opened and closed again. Poll the obtained set every
        // 2 s instead and update the flags; no widget is touched (the overlay is collapsed,
        // and the reopen path re-applies visibility anyway).
        //
        // Runs on the update thread, which owns the pool. It asks through the controller
        // the game thread published and never walks the object array to find one.
        auto refresh_collected_closed() -> void
        {
            const auto now = std::chrono::steady_clock::now();
            if (now < m_next_collected_poll)
            {
                return;
            }
            m_next_collected_poll = now + std::chrono::seconds(2);
            UObject* ctx = published_pc();
            if (!ctx)
            {
                return;
            }
            std::unordered_set<std::wstring> collected;
            if (!Collected::gather(collected, ctx))
            {
                return;   // unreadable
            }
            if (m_guid_dots.empty())
            {
                // No pool until the map is opened once; the in-world markers need the set now.
                m_collected = std::move(collected);
                m_collected_known = true;
                return;
            }
            if (m_collected_applied && collected == m_collected)
            {
                return;   // nothing picked up since last look
            }
            const bool first = !m_collected_applied;
            size_t hidden = 0;
            for (const auto& gd : m_guid_dots)
            {
                if (gd.dot_index >= m_dots.size())
                {
                    continue;
                }
                const bool is_collected = collected.contains(gd.key);
                hidden += is_collected ? 1 : 0;
                m_dots[gd.dot_index].base_hidden = is_collected;
            }
            recompute_found(collected, true);   // found/total badges
            if (!first)
            {
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] collected changed with the map closed: {} of {} collectables now hidden\n"),
                    hidden, m_guid_dots.size());
            }
        }

        // ⚠ never re-parent pooled widgets on refresh: 5k AddChild churn per
        // open crashed both the Lua prototype and the first P1.5 build.
        auto refresh_collected() -> void
        {
            if (m_guid_dots.empty())
            {
                return;
            }
            std::unordered_set<std::wstring> collected;
            if (!Collected::gather(collected, world_pc()))
            {
                return;
            }
            size_t hidden = 0;
            std::unordered_set<std::wstring> dot_keys;
            dot_keys.reserve(m_guid_dots.size());
            for (const auto& gd : m_guid_dots)
            {
                if (gd.dot_index >= m_dots.size())
                {
                    continue;
                }
                const bool is_collected = collected.contains(gd.key);
                hidden += is_collected ? 1 : 0;
                m_dots[gd.dot_index].base_hidden = is_collected;
                dot_keys.insert(gd.key);
            }
            recompute_found(collected, true);   // keep the found/total badges current
            apply_layer_visibility();
            // Diagnose "collected effigy still shows": an obtained key that matches NO
            // dot means we hold a wrong/stale GUID for that effigy (or note) -- the
            // copper-style version drift. A 32-hex key is an effigy GUID; anything else
            // (e.g. "Day11") is a note name.
            auto is_hex32 = [](const std::wstring& s) {
                if (s.size() != 32)
                {
                    return false;
                }
                for (wchar_t c : s)
                {
                    if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F')))
                    {
                        return false;
                    }
                }
                return true;
            };
            size_t orphan_effigy = 0, orphan_note = 0;
            for (const auto& k : collected)
            {
                if (dot_keys.contains(k))
                {
                    continue;
                }
                (is_hex32(k) ? orphan_effigy : orphan_note)++;
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] collected refresh: {} hidden; {} obtained-effigy + {} obtained-note keys "
                    "match no dot (stale GUIDs?)\n"),
                hidden, orphan_effigy, orphan_note);
        }

        // Paint at most `budget` pending icon textures per call (non-blocking).
        // Runs across ticks so placement stays instant and icons pop in smoothly;
        // painting all of them inline froze the game for upstream.
        //
        // Loading happens on the game thread (see tick_load_icons); this only
        // reads the finished index, and only once m_icons_ready says the writes
        // are published.
        size_t m_icon_scan = 0;       // background pass: every dot, painted or not
        size_t m_icon_scan_vis = 0;   // priority pass: only what is on screen

        // Swap one dot's colour square for its icon. Returns false if it is already
        // painted, has no icon, or the texture is not loaded.
        auto paint_one(Dot& d) -> bool
        {
            if (!d.icon || d.icon_applied || !d.widget)
            {
                return false;
            }
            auto* tex = layer_texture(d.icon);
            if (!tex)
            {
                return false;
            }
            Engine::ParamsSetBrushFromTexture brush{tex, false};
            Engine::call(d.widget, L"SetBrushFromTexture", brush);
            Style::make_image(d.widget, d.base_size);   // full icon, no circular crop
            Engine::ParamsSetColorAndOpacity col{Style::icon_is_glyph(d.icon)
                                                    ? d.color
                                                    : Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}};
            Engine::call(d.widget, L"SetColorAndOpacity", col);
            d.icon_applied = true;
            return true;
        }

        // One sweep of the pool, painting at most `budget`. `cursor` is carried across
        // calls so successive passes resume rather than restart. A sweep visits each
        // dot at most once, so SIZE_MAX means "paint everything eligible, now".
        auto paint_pass(size_t budget, bool visible_only, size_t& cursor) -> size_t
        {
            size_t painted = 0, scanned = 0;
            const size_t n = m_dots.size();
            while (scanned < n && painted < budget)
            {
                Dot& d = m_dots[cursor % n];
                ++cursor;
                ++scanned;
                if (visible_only && (!is_layer_on(d.layer_id) || d.base_hidden))
                {
                    continue;
                }
                painted += paint_one(d) ? 1 : 0;
            }
            return painted;
        }

        // Paint at most `budget` pending icon textures per call (non-blocking).
        // Runs across ticks so placement stays instant and icons pop in smoothly;
        // painting all of them inline froze the game for upstream.
        //
        // Visible dots first. Only ~1.1k of ~7.6k dots are on at once, so a flat
        // round-robin spent most of its budget on dots nobody could see -- which is
        // what made the map open as colour squares for ~19 ticks. The background pass
        // still runs afterwards, so a layer toggled on later is already painted and
        // pops in clean instead of flashing squares of its own.
        //
        // Loading happens on the game thread (see tick_load_icons); this only
        // reads the finished index, and only once m_icons_ready says the writes
        // are published.
        auto paint_icons_batch(size_t budget) -> void
        {
            if (!g_icons_enabled || m_dots.empty() || !m_icons_ready.load(std::memory_order_acquire))
            {
                return;
            }
            size_t painted = paint_pass(budget, true, m_icon_scan_vis);
            if (painted < budget)
            {
                painted += paint_pass(budget - painted, false, m_icon_scan);
            }
            if (painted > 0 && !m_logged_paint)
            {
                m_logged_paint = true;
                Output::send<LogLevel::Default>(STR("[Lodestone] icon paint: {} dots painted\n"), painted);
            }
        }

        // Render-transform scale for a dot at the current map zoom.
        //
        // Four in-game measurements, each one killing a model:
        //
        //   slot 4px   (clamp(14/z,4,40))  -> tiny + blurry
        //   slot 22px  (clamp(14*sqrt z))  -> grey slabs
        //   slot 1.9px (14*z^-0.75)        -> dots VANISH at z=14.2
        //   slot 14px  (14*z^0)            -> ~200px slabs at z=14.2
        //
        // The last two settle it: rendered = slot * zoom (the map's transform DOES
        // scale us), and a sub-pixel slot is culled by Slate before it ever renders.
        // Those two facts together make SetSize unusable for this -- a constant 14px
        // on screen at z=14.2 needs a ~1px slot, which is exactly the size that
        // disappears.
        //
        // So stop resizing the slot. Keep it fixed at base_size and counter-scale with
        // a render transform, which scales about the centre pivot and therefore does
        // not move the dot off its point:
        //
        //     rendered = base * zoom * scale
        //     scale    = DotScale * zoom^(DotGrowth - 1)
        //     => rendered = base * DotScale * zoom^DotGrowth
        //
        // DotGrowth = 0 gives a constant-size pin at every zoom. The slot stays 14px
        // regardless, so nothing is ever culled for being too small.
        static auto dot_render_scale(double zoom) -> double
        {
            const double z = zoom > 0.01 ? zoom : 1.0;
            return std::clamp(g_dot_scale * std::pow(z, g_dot_growth - 1.0), 0.01, 8.0);
        }

        auto current_zoom(UObject* mask) -> double
        {
            double zoom = 1.0;
            UObject* w = mask;
            for (int i = 0; i < 6 && w; ++i)
            {
                if (auto* xf = w->GetValuePtrByPropertyNameInChain<double>(STR("RenderTransform")))
                {
                    const double sx = xf[2];   // Translation(2d), then Scale.X
                    if (sx > 0.01 && sx < 100.0)
                    {
                        zoom *= sx;
                    }
                }
                struct
                {
                    UObject* ReturnValue{};
                } parent{};
                if (!Engine::call(w, L"GetParent", parent))
                {
                    break;
                }
                w = parent.ReturnValue;
            }
            return zoom;
        }

        auto sync_dot_scale(UObject* mask) -> void
        {
            const double zoom = current_zoom(mask);
            if (zoom <= 0.0 || std::abs(zoom - m_applied_zoom) / m_applied_zoom < 0.05)
            {
                return;
            }
            m_applied_zoom = zoom;
            const double scale = dot_render_scale(zoom);
            if (m_zoom_log_budget > 0)
            {
                --m_zoom_log_budget;
                Output::send<LogLevel::Default>(STR("[Lodestone] zoom={} -> scale {} -> ~{}px on screen\n"),
                                                zoom, scale, 14.0 * zoom * scale);
            }
            for (const auto& d : m_dots)
            {
                if (!d.slot)
                {
                    continue;
                }
                Engine::ParamsSetRenderScale rs{{scale, scale}};
                Engine::call(d.widget, L"SetRenderScale", rs);
            }
        }

        // Find a full-screen canvas to host the panel (the map body root is
        // inset by the decorative frame; WBP_Map_Base's root spans the screen).
        //
        // Visibility must NOT decide identity. WBP_Map_Base outlives the map body --
        // it survives closing and reopening the map -- but it is not visible on every
        // tick. Treating "not visible right now" as "not there" made this flap, and a
        // flap here means the panel gets rebuilt on a different root while the old
        // canvas is still alive on this one: two panels, only the newest polled. So
        // prefer a visible base, but accept an invisible one rather than fall back to
        // a root with a different lifetime.
        // The screen-fixed canvas to hang the panel on: WBP_Map_Base_C's root.
        //
        // Returns nullptr, NOT a fallback, when no base is available. The fallback
        // used to be the map body's root, and that is what doubled the legend twice:
        // WBP_Map_Base_C dies and respawns when the map is rebuilt, so for a tick or
        // two FindAllOf sees none, we commit to the body root instead, and now there
        // is a panel on a DIFFERENT lifetime that outlives nothing and gets orphaned
        // the moment the base returns. Skipping the build for one tick costs nothing;
        // the body root was never a correct parent anyway -- it pans with the map.
        auto screen_canvas() -> UObject*
        {
            // The update thread listed the bases (MapFind::bases); prove each is still alive
            // before touching it -- the list is up to one tick old.
            std::vector<UObject*> bases;
            bases.reserve(m_frame_bases.size());
            for (const auto& b : m_frame_bases)
            {
                if (slot_live(b.obj, b.idx))
                {
                    bases.push_back(b.obj);
                }
            }
            UObject* stored_root = nullptr;   // the base we already built on, if still alive
            bool stored_visible = false;      // ...and whether it is the one on screen now
            UObject* visible = nullptr;
            UObject* invisible = nullptr;
            for (auto* base : bases)
            {
                if (!base)
                {
                    continue;
                }
                auto** tree = base->GetValuePtrByPropertyNameInChain<UObject*>(STR("WidgetTree"));
                if (!tree || !*tree)
                {
                    continue;
                }
                auto** r = (*tree)->GetValuePtrByPropertyNameInChain<UObject*>(STR("RootWidget"));
                if (!r || !*r || Engine::class_name(*r) != L"CanvasPanel")
                {
                    continue;
                }
                Engine::ParamsIsVisible vis{};
                const bool is_vis = Engine::call(base, L"IsVisible", vis) && vis.ReturnValue;
                // Comparing NAMES, not pointers: the stored name is a string, so this is
                // safe even if the old canvas has been collected.
                if (!m_panel_root_name.empty() && (*r)->GetFullName() == m_panel_root_name)
                {
                    stored_root = *r;
                    stored_visible = is_vis;
                }
                if (is_vis)
                {
                    if (!visible)
                    {
                        visible = *r;
                    }
                }
                else if (!invisible)
                {
                    invisible = *r;
                }
            }
            // STICKY (common case): the base we already built on is still the one on
            // screen -- keep it. Do NOT migrate while ours is visible; that is what
            // orphaned the old panel and cost two doubled legends.
            const auto now = std::chrono::steady_clock::now();
            if (stored_root && stored_visible)
            {
                if (m_swap_pending)
                {
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] panel: map base flickered for {} ms -- held, no rebuild\n"),
                        std::chrono::duration_cast<std::chrono::milliseconds>(now - m_swap_since).count());
                    m_swap_pending = false;
                }
                m_stored_seen_visible = now;
                return stored_root;
            }
            // ORPHANED: our base is still alive but no longer visible, while a DIFFERENT
            // base is now shown. Leaving + re-entering the map (or a server world
            // transition) tears down the old WBP_Map_Base and builds a fresh one; the
            // old instance lingers un-collected, so plain stickiness pins us to a hidden
            // base forever and the legend never returns on reopen (Kenny, 2026-07-18).
            // Migrate to the visible base. build_panel rebuilds there and its named
            // sweep keeps the move from doubling. Migrate ONLY when a base is actually
            // visible -- a bare invisible flicker mid-rebuild must not orphan us, so fall
            // through to holding the stored base in that case.
            //
            // HOLD A FLICKER (crash 2026-10-18): with the config modal open, our base read
            // hidden and the other one visible for well under a second, then flipped back.
            // Migrating on each flip rebuilt the panel twice in 0.7 s -- RemoveChild on one
            // base, a fresh panel + modal on the other, then all of it again -- and the game
            // crashed a second later. So when our base was on screen moments ago, a swap
            // must hold for kSwapHold before we move; a real map rebuild outlasts that. A
            // base that has been hidden a while (map closed, then reopened on a new base)
            // still migrates at once, so the legend does not come back late.
            if (visible)
            {
                if (stored_root)
                {
                    // A hold starts only if our base was on screen moments ago, and once
                    // started it runs its full kSwapHold from the FIRST sighting --
                    // "nothing visible" ticks in between neither restart nor cut it short,
                    // so a real rebuild always migrates kSwapHold after it began.
                    constexpr auto kSwapHold = std::chrono::milliseconds(1200);
                    constexpr auto kRecentlyShown = std::chrono::seconds(2);
                    if (!m_swap_pending && now - m_stored_seen_visible < kRecentlyShown)
                    {
                        m_swap_pending = true;
                        m_swap_since = now;
                    }
                    if (m_swap_pending && now - m_swap_since < kSwapHold)
                    {
                        return stored_root;   // hold: maybe a flicker
                    }
                    m_swap_pending = false;
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] panel: map base swapped, migrating off the hidden one\n"));
                }
                m_swap_pending = false;   // (no stored base: a stale hold must not carry over)
                return visible;
            }
            if (stored_root)
            {
                // nothing visible this tick: hold, do not orphan. A pending swap hold keeps
                // its start time (resetting it here made the hold restart on every gap).
                return stored_root;
            }
            m_swap_pending = false;
            return invisible;   // may be null: caller waits rather than guessing
        }

        // The panel canvas is still the object we built. Its rows (checkboxes, labels,
        // cards) are its children, so they live and die with it.
        auto panel_live() const -> bool
        {
            return slot_live(m_panel_canvas, m_panel_canvas_idx);
        }
        // Forget the panel -- pointer writes only, safe after it was collected.
        auto drop_panel() -> void
        {
            m_panel_canvas = nullptr;
            m_panel_canvas_idx = -1;
            m_panel_slot = nullptr;
            m_card_canvas = nullptr;
            m_card_slot = nullptr;
            m_relic_name_lbl = nullptr;
            m_pal_name_lbl = nullptr;
            m_panel_rows.clear();
            m_panel_cats.clear();
            m_panel_relayout = false;
            m_panel_first_poll = true;
        }

        // Build the interface panel once per map instance, in a screen-fixed
        // canvas (not the panning map canvas). Rows: [checkbox][dot][label].
        auto build_panel(UObject* root_in) -> void
        {
            if (!root_in)
            {
                return;
            }
            UObject* root = screen_canvas();
            if (m_panel_canvas && !panel_live())
            {
                // The panel died with its map base (rebuilt on a map/world change). Drop
                // the pointers without touching them; the rows' checkboxes and labels went
                // with it, and poll_panel / refresh_nearest must not call into them.
                drop_panel();
            }
            if (!root)
            {
                // No map base this tick. Wait for one; never fall back to the map body
                // root, which is a different lifetime and pans with the map.
                return;
            }
            // Key the panel's lifetime on its OWN root, not the map body's. Same root
            // => the panel we built is still alive and still parented; keep polling it
            // and do not build a second one.
            //
            // A changed root now means something screen_canvas could not find our old
            // root -- i.e. that widget tree is really gone and took our canvas with
            // it. (Before the sticky check it could also mean "we changed our mind",
            // which left a live orphan on a live root: the doubled legend.) So the
            // pointers can be dropped WITHOUT touching them -- they may already be
            // collected -- and rebuilt below.
            const std::wstring root_name = root->GetFullName();
            if (m_panel_canvas)
            {
                if (m_panel_root_name == root_name)
                {
                    return;
                }
                drop_panel();
            }
            auto* canvas_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
            if (!canvas_class)
            {
                return;
            }
            // Sweep any stale panel left on THIS root before building a fresh one.
            // We only ever reach here on a first build or a migrate, and only for the
            // live base screen_canvas just returned, so touching its children is
            // dangling-safe. A base reused across map opens (or the one we migrate back
            // onto) can still carry our previous panel; without this sweep the migrate
            // would stack a second legend -- the doubled-icon lesson, applied to the
            // panel. Prefix match because StaticConstructObject may suffix the name
            // ("_1") while a just-swept panel still holds it pending GC.
            {
                std::vector<UObject*> stale;
                const int32_t nchild = Engine::children_count(root);
                for (int32_t i = 0; i < nchild; ++i)
                {
                    UObject* c = Engine::child_at(root, i);
                    if (c && Engine::widget_name(c).starts_with(L"Lodestone_Panel"))
                    {
                        stale.push_back(c);
                    }
                }
                for (UObject* s : stale)
                {
                    Engine::ParamsRemoveChild rc{s, false};
                    Engine::call(root, L"RemoveChild", rc);
                }
                if (!stale.empty())
                {
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] swept {} stale panel(s) off a reused map base\n"), stale.size());
                }
            }
            // panel container
            {
                FStaticConstructObjectParameters params{canvas_class, root};
                params.Name = FName(STR("Lodestone_Panel"));
                m_panel_canvas = UObjectGlobals::StaticConstructObject(params);
            }
            if (!m_panel_canvas)
            {
                return;
            }
            m_panel_canvas_idx = m_panel_canvas->GetInternalIndex();
            Engine::ParamsAddChildToCanvas add{m_panel_canvas, nullptr};
            if (!Engine::call(root, L"AddChildToCanvas", add) || !add.ReturnValue)
            {
                m_panel_canvas = nullptr;
                return;
            }
            m_panel_slot = add.ReturnValue;
            {
                // Top-RIGHT, not top-left: vanilla draws the map's live coordinate
                // readout in the top-left corner, and the panel sat on top of it.
                // Widening the panel for the distance column (190 -> 250) made that
                // worse, and the coord readout is not decoration -- it is the only
                // way to check a "found X at map (a,b)" report against our data.
                //
                // Anchor and alignment both go to the right edge so the panel grows
                // leftward: with alignment X = 1 the offset is measured to its RIGHT
                // edge, so kPanelMargin is a true margin at any resolution and any
                // panel width. (Point anchor => Offsets is {X, Y, Width, Height}.)
                Engine::ParamsSetAnchors anch{1, 0, 1, 0};
                Engine::call(m_panel_slot, L"SetAnchors", anch);
                Engine::ParamsSetAlignment align{{1.0, 0.0}};
                Engine::call(m_panel_slot, L"SetAlignment", align);
            }
            // Log the root's identity, not a label. The old line printed
            // "map-base-screen" for BOTH a first build and a rebuild onto a different
            // base instance, so a doubled panel looked identical to a healthy one --
            // the name is what distinguishes them, and a second line here at all now
            // means a rebuild happened and is worth explaining.
            Output::send<LogLevel::Default>(STR("[Lodestone] panel parent: {} (build #{})\n"), root_name,
                                            ++m_panel_builds);
            m_panel_root_name = root->GetFullName();
            layout_panel();
        }

        // (Re)build the panel's contents inside the existing canvas. Runs on the
        // first build and again on every fold, because folding changes both which
        // rows exist and the panel's height -- so the slot's offsets have to be
        // re-pushed, not just the widgets rebuilt. Rebuilding beats hiding here: a
        // folded row then costs no height, and the widget count is small enough
        // (tens, not the thousands the dot pool deals with) that pooling is noise.
        auto layout_panel() -> void
        {
            if (!panel_live() || !m_panel_slot)
            {
                return;
            }
            auto* canvas_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            auto* cb_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CheckBox"));
            auto* txt_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.TextBlock"));
            if (!canvas_class || !image_class || !cb_class || !txt_class)
            {
                return;
            }
            Engine::ParamsNone none{};
            Engine::call(m_panel_canvas, L"ClearChildren", none);
            m_panel_rows.clear();
            m_panel_cats.clear();
            m_card_canvas = nullptr;   // a child of m_panel_canvas: died with ClearChildren
            m_card_slot = nullptr;
            m_relic_name_lbl = nullptr;   // header-label refs die with the cleared children
            m_pal_name_lbl = nullptr;
            // Every checkbox below is seeded from our own state, so the next poll
            // has to adopt what it reads rather than treat it as a user toggle.
            m_panel_first_poll = true;

            // Menu closed: draw the compact cog launcher (top-right) and stop. The whole
            // panel is just this one button + its invisible click target -- no tabs, no card.
            if (!m_menu_open)
            {
                render_launcher_cog(image_class, cb_class);
                return;
            }

            const bool modal = m_menu_open;
            const auto items = panel_items();
            auto item_h = [](const PanelItem& it) -> double {
                switch (it.kind)
                {
                case PanelItem::Title:
                    return 30.0;
                case PanelItem::Header:
                    return 22.0;   // includes top gap before the header
                default:
                    return 19.0;
                }
            };
            // Accordions are gone (2026-07-19): the menu is a tabbed modal, so every row of
            // the active tab shows. Kept for render-loop index parity with the item vector.
            std::vector<bool> shown(items.size(), true);

            // Metrics. The modal card is wider than the old right rail and lays its menu items
            // (Pick / Button / Tab) in a 2-column grid to stay compact; a wide Pill spans the
            // whole width. Tabs sit three-across at the top.
            const double width = modal ? 460.0 : 280.0;
            const double padX = modal ? 14.0 : 8.0, gap = 6.0, pillH = 28.0, rgap = 6.0;
            const double cellW = (width - 2.0 * padX - gap) / 2.0;
            const double fullW = width - 2.0 * padX;
            const double pickH = 26.0, buttonH = 32.0, chipW = 26.0, chipH = 24.0, chipGap = 4.0;
            const double tabH = 30.0, tabGap = 6.0, topPad = 6.0;
            struct Slot
            {
                double x, y, w, h;
            };
            std::vector<Slot> slot(items.size(), {0, 0, 0, 0});
            double content_h = topPad;
            {
                double yy = topPad;
                int col = 0;                // 0/1 within the 2-column grid
                double grid_rowH = pillH;   // height of the current grid row (per style)
                double chipx = -1.0;        // >=0 while mid A-Z chip-run
                int tab_col = 0;            // 0..2 across the tab bar
                auto close_grid = [&]() {
                    if (col == 1)
                    {
                        yy += grid_rowH + rgap;
                        col = 0;
                    }
                };
                auto close_chips = [&]() {
                    if (chipx >= 0)
                    {
                        yy += chipH + rgap;
                        chipx = -1.0;
                    }
                };
                auto close_tabs = [&]() {
                    if (tab_col > 0)
                    {
                        yy += tabH + gap;
                        tab_col = 0;
                    }
                };
                auto close_runs = [&]() {
                    close_grid();
                    close_chips();
                    close_tabs();
                };
                for (size_t i = 0; i < items.size(); ++i)
                {
                    if (!shown[i])
                    {
                        continue;
                    }
                    const auto& it = items[i];
                    if (it.kind != PanelItem::Row)   // Title / Header: full width, closes any run
                    {
                        close_runs();
                        slot[i] = {padX, yy, fullW, item_h(it)};
                        yy += item_h(it);
                        continue;
                    }
                    if (it.style == PanelItem::Tab)
                    {
                        close_grid();
                        close_chips();
                        const double tabW = (fullW - 2.0 * tabGap) / 3.0;
                        slot[i] = {padX + tab_col * (tabW + tabGap), yy, tabW, tabH};
                        if (++tab_col == 3)
                        {
                            yy += tabH + gap;
                            tab_col = 0;
                        }
                        continue;
                    }
                    close_tabs();
                    if (it.style == PanelItem::Chip)
                    {
                        close_grid();
                        if (chipx < 0)
                        {
                            chipx = padX;
                        }
                        else if (chipx + chipW > width - padX)   // wrap the rail
                        {
                            yy += chipH + chipGap;
                            chipx = padX;
                        }
                        slot[i] = {chipx, yy, chipW, chipH};
                        chipx += chipW + chipGap;
                        continue;
                    }
                    close_chips();
                    // A wide Pill (the effigy/pal toggle) or wide Pick (a hint line) spans the
                    // whole width; everything else grids 2-up in the modal. The launcher (not
                    // modal) has only a Title + one Button, so the grid never triggers there.
                    const bool grid2 = !it.wide &&
                                       (it.style == PanelItem::Pill ||
                                        (modal && (it.style == PanelItem::Pick || it.style == PanelItem::Button)));
                    if (grid2)
                    {
                        grid_rowH = (it.style == PanelItem::Pill)
                                        ? pillH
                                        : (it.style == PanelItem::Button ? buttonH : pickH);
                        slot[i] = {(col == 0) ? padX : (padX + cellW + gap), yy, cellW, grid_rowH};
                        if (col == 0)
                        {
                            col = 1;
                        }
                        else
                        {
                            col = 0;
                            yy += grid_rowH + rgap;
                        }
                    }
                    else   // full-width row (wide Pill/Pick, or a launcher Button)
                    {
                        close_grid();
                        const double h = (it.style == PanelItem::Button)
                                             ? buttonH
                                             : (it.style == PanelItem::Pick ? pickH : pillH);
                        slot[i] = {padX, yy, fullW, h};
                        yy += h + rgap;
                    }
                }
                close_runs();
                content_h = yy;
            }
            const double height = content_h + 8.0;   // bottom padding

            // ---- Mode setup: right-rail launcher vs full-screen modal ----------------------
            UObject* target = m_panel_canvas;
            if (modal)
            {
                // The panel canvas fills the screen so the backdrop can cover the map.
                Engine::ParamsSetAnchors fa{0, 0, 1, 1};
                Engine::call(m_panel_slot, L"SetAnchors", fa);
                Engine::ParamsSetAlignment a0{{0.0, 0.0}};
                Engine::call(m_panel_slot, L"SetAlignment", a0);
                Engine::ParamsSetOffsets fo{0.0f, 0.0f, 0.0f, 0.0f};
                Engine::call(m_panel_slot, L"SetOffsets", fo);
                // Opaque backdrop: hides the map AND (Vis_Visible, not HitTestInvisible) eats
                // clicks so nothing reaches the map under it. Anchor-filled, not px-sized.
                {
                    FStaticConstructObjectParameters bp{image_class, m_panel_canvas};
                    if (UObject* back = UObjectGlobals::StaticConstructObject(bp))
                    {
                        Style::make_round(back, 0.0);
                        Engine::ParamsSetColorAndOpacity c{{0.02f, 0.03f, 0.06f, 0.97f}};
                        Engine::call(back, L"SetColorAndOpacity", c);
                        Engine::ParamsSetVisibility v{Engine::Vis_Visible};
                        Engine::call(back, L"SetVisibility", v);
                        Engine::ParamsAddChildToCanvas add{back, nullptr};
                        if (Engine::call(m_panel_canvas, L"AddChildToCanvas", add) && add.ReturnValue)
                        {
                            Engine::ParamsSetAnchors ba{0, 0, 1, 1};
                            Engine::call(add.ReturnValue, L"SetAnchors", ba);
                            Engine::ParamsSetOffsets bo{0.0f, 0.0f, 0.0f, 0.0f};
                            Engine::call(add.ReturnValue, L"SetOffsets", bo);
                        }
                    }
                }
                // Centred card canvas -- a centre anchor + centre alignment centres it with no
                // viewport-size query. Its children are positioned card-relative.
                {
                    FStaticConstructObjectParameters cp{canvas_class, m_panel_canvas};
                    cp.Name = FName(STR("Lodestone_Card"));
                    m_card_canvas = UObjectGlobals::StaticConstructObject(cp);
                }
                if (m_card_canvas)
                {
                    Engine::ParamsAddChildToCanvas add{m_card_canvas, nullptr};
                    if (Engine::call(m_panel_canvas, L"AddChildToCanvas", add) && add.ReturnValue)
                    {
                        m_card_slot = add.ReturnValue;
                        Engine::ParamsSetAnchors ca{0.5f, 0.5f, 0.5f, 0.5f};
                        Engine::call(m_card_slot, L"SetAnchors", ca);
                        Engine::ParamsSetAlignment cal{{0.5, 0.5}};
                        Engine::call(m_card_slot, L"SetAlignment", cal);
                        Engine::ParamsSetOffsets co{0.0f, 0.0f, static_cast<float>(width),
                                                    static_cast<float>(height)};
                        Engine::call(m_card_slot, L"SetOffsets", co);
                        target = m_card_canvas;
                    }
                }
                if (target == m_panel_canvas)
                {
                    return;   // card build failed; do not dump the menu onto the backdrop
                }
            }
            else
            {
                // Right rail: anchored + aligned to the top-right, grows leftward. X is
                // negative because the slot is aligned to the right edge (see build_panel).
                Engine::ParamsSetAnchors anch{1, 0, 1, 0};
                Engine::call(m_panel_slot, L"SetAnchors", anch);
                Engine::ParamsSetAlignment align{{1.0, 0.0}};
                Engine::call(m_panel_slot, L"SetAlignment", align);
                Engine::ParamsSetOffsets offs{static_cast<float>(-kPanelMargin), static_cast<float>(kPanelMargin),
                                              static_cast<float>(width), static_cast<float>(height)};
                Engine::call(m_panel_slot, L"SetOffsets", offs);
            }

            // Helpers target the ACTIVE canvas (card in modal, panel otherwise).
            auto add_to_panel = [&](UObject* w, double x, double y, double w_, double h_) -> UObject* {
                Engine::ParamsAddChildToCanvas a{w, nullptr};
                if (!Engine::call(target, L"AddChildToCanvas", a) || !a.ReturnValue)
                {
                    return nullptr;
                }
                Engine::ParamsSetAlignment al{{0.0, 0.0}};
                Engine::call(a.ReturnValue, L"SetAlignment", al);
                Engine::ParamsSetAutoSize aut{false};
                Engine::call(a.ReturnValue, L"SetAutoSize", aut);
                Engine::ParamsSetSize sz{{w_, h_}};
                Engine::call(a.ReturnValue, L"SetSize", sz);
                Engine::ParamsSetPosition p{{x, y}};
                Engine::call(a.ReturnValue, L"SetPosition", p);
                return a.ReturnValue;
            };
            // Card / panel background.
            {
                FStaticConstructObjectParameters params{image_class, target};
                UObject* bg = UObjectGlobals::StaticConstructObject(params);
                if (bg)
                {
                    if (modal)
                    {
                        // Gold-bordered card, near-opaque, over the dark backdrop.
                        Style::make_round(bg, 12.0, 2.0, Style::kAccentR, Style::kAccentG, Style::kAccentB, 0.85f);
                        Engine::ParamsSetColorAndOpacity c{{0.055f, 0.098f, 0.16f, 0.99f}};
                        Engine::call(bg, L"SetColorAndOpacity", c);
                    }
                    else
                    {
                        Style::make_round(bg, 8.0);
                        Engine::ParamsSetColorAndOpacity c{{0.055f, 0.098f, 0.16f, 0.94f}};
                        Engine::call(bg, L"SetColorAndOpacity", c);
                    }
                    Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                    Engine::call(bg, L"SetVisibility", v);
                    add_to_panel(bg, 0, 0, width, height);
                }
            }
            // A thin label helper (title / header / row text). Returns the widget so callers
            // that retext it later (the dynamic headers) can keep it.
            auto add_label = [&](const wchar_t* text, double x, double y, double w_, int font, float r, float g,
                                 float b, float a) -> UObject* {
                FStaticConstructObjectParameters tp{txt_class, target};
                UObject* txt = UObjectGlobals::StaticConstructObject(tp);
                if (!txt)
                {
                    return nullptr;
                }
                Engine::ParamsSetText st{FText(text)};
                Engine::call(txt, L"SetText", st);
                Style::set_font_size(txt, font);
                // FSlateColor, not FLinearColor -- rule 0 pins the colour so a label can't
                // flip to the foreground default.
                Engine::ParamsSetTextColor tc{{r, g, b, a}, 0};
                Engine::call(txt, L"SetColorAndOpacity", tc);
                Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                Engine::call(txt, L"SetVisibility", v);
                add_to_panel(txt, x, y, w_, 16);
                return txt;
            };
            // A 1px separator line.
            auto add_rule = [&](double x, double y, double w_) {
                FStaticConstructObjectParameters params{image_class, target};
                UObject* line = UObjectGlobals::StaticConstructObject(params);
                if (!line)
                {
                    return;
                }
                Style::make_round(line);
                Engine::ParamsSetColorAndOpacity c{{1.0f, 1.0f, 1.0f, 0.12f}};
                Engine::call(line, L"SetColorAndOpacity", c);
                Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                Engine::call(line, L"SetVisibility", v);
                add_to_panel(line, x, y, w_, 1.0);
            };

            for (size_t i = 0; i < items.size(); ++i)
            {
                const auto& it = items[i];
                if (!shown[i])
                {
                    continue;
                }
                const Slot& s = slot[i];
                if (it.kind == PanelItem::Title)
                {
                    add_label(it.label, s.x + 4, s.y + 4, s.w - 8, modal ? 16 : 15, 0.96f, 0.97f, 1.0f, 1.0f);
                    add_rule(s.x + 2, s.y + 26, s.w - 4);
                    continue;
                }
                if (it.kind == PanelItem::Header)
                {
                    // A plain section label (no checkbox -- accordions are gone). An empty
                    // label is the footer divider: just the rule, closing the grid above it.
                    if (it.label && it.label[0] != L'\0')
                    {
                        add_label(it.label, s.x + 2, s.y + 8, s.w - 6, 9, 0.60f, 0.69f, 0.84f, 1.0f);
                    }
                    add_rule(s.x + 2, s.y + item_h(it) - 3, s.w - 4);
                    continue;
                }
                const double rh = s.h > 0 ? s.h : pillH;
                // Flat-card looks: Pick (menu item), Chip (A-Z rail), Button (action), Tab
                // (active-highlighted). Highlight comes from `selected`, NOT is_layer_on.
                if (it.style != PanelItem::Pill)
                {
                    const bool sel = it.selected;
                    const bool button_like = (it.style == PanelItem::Button || it.style == PanelItem::Tab);
                    UObject* flat_card = nullptr;
                    {
                        FStaticConstructObjectParameters bp{image_class, target};
                        if (UObject* card = UObjectGlobals::StaticConstructObject(bp))
                        {
                            Style::make_round(card, it.style == PanelItem::Chip ? 6.0 : 7.0);
                            Engine::ParamsSetColorAndOpacity c{pick_fill(button_like, sel)};
                            Engine::call(card, L"SetColorAndOpacity", c);
                            Engine::ParamsSetVisibility cv{Engine::Vis_HitTestInvisible};
                            Engine::call(card, L"SetVisibility", cv);
                            add_to_panel(card, s.x, s.y, s.w, rh);
                            flat_card = card;
                        }
                    }
                    // Optional icon at a Pick row's left (effigy type -> its own Pal-statue
                    // icon, so the picker matches the map). Reserve the pad whenever the row
                    // carries an icon so the layout is stable even before textures finish
                    // loading; draw the art once it is ready.
                    const double icon_pad = (it.icon && it.style == PanelItem::Pick) ? 20.0 : 0.0;
                    if (icon_pad > 0.0)
                    {
                        FStaticConstructObjectParameters sp{image_class, target};
                        if (UObject* sw = UObjectGlobals::StaticConstructObject(sp))
                        {
                            UObject* tex = m_icons_ready.load(std::memory_order_acquire) ? layer_texture(it.icon)
                                                                                         : nullptr;
                            if (tex)
                            {
                                Engine::ParamsSetBrushFromTexture b{tex, false};
                                Engine::call(sw, L"SetBrushFromTexture", b);
                                Style::make_image(sw, 16.0);
                                Engine::ParamsSetColorAndOpacity c{
                                    Style::icon_is_glyph(it.icon) ? Engine::FLinearColor_{it.r, it.g, it.b, 1.0f}
                                                                  : Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}};
                                Engine::call(sw, L"SetColorAndOpacity", c);
                                Engine::ParamsSetVisibility iv{Engine::Vis_HitTestInvisible};
                                Engine::call(sw, L"SetVisibility", iv);
                                add_to_panel(sw, s.x + 8.0, s.y + (rh - 16.0) / 2.0, 16.0, 16.0);
                            }
                        }
                    }
                    // label: left-aligned for Pick (the real name), centred otherwise
                    float lr = 0.80f, lg = 0.85f, lb = 0.92f;
                    if (button_like && sel)
                    {
                        lr = 0.06f;
                        lg = 0.06f;
                        lb = 0.06f;   // dark text on the amber active Tab / Apply
                    }
                    else if (sel)
                    {
                        lr = 1.0f;
                        lg = 1.0f;
                        lb = 1.0f;
                    }
                    if (it.inert)
                    {
                        lr = 0.42f;
                        lg = 0.45f;
                        lb = 0.50f;
                    }
                    const int font = it.style == PanelItem::Chip ? 10 : (button_like ? 12 : 11);
                    const double lx = (it.style == PanelItem::Pick) ? s.x + 10.0 + icon_pad : s.x + 3.0;
                    const double lw = s.w - ((it.style == PanelItem::Pick) ? 16.0 + icon_pad : 6.0);
                    if (UObject* lbl = add_label(it.label, lx, s.y + (rh - 16.0) / 2.0, (lw > 8.0 ? lw : 8.0), font,
                                                 lr, lg, lb, 1.0f))
                    {
                        Engine::ParamsSetClipping clip{1};   // EWidgetClipping::ClipToBounds
                        Engine::call(lbl, L"SetClipping", clip);
                        if (it.style != PanelItem::Pick)
                        {
                            Engine::ParamsSetJustification jc{1};   // ETextJustify::Center
                            Engine::call(lbl, L"SetJustification", jc);
                        }
                    }
                    {
                        FStaticConstructObjectParameters cbp{cb_class, target};
                        if (UObject* cb = UObjectGlobals::StaticConstructObject(cbp))
                        {
                            Style::make_checkbox_clear(cb);
                            Engine::ParamsSetVisibility v{Engine::Vis_Visible};
                            Engine::call(cb, L"SetVisibility", v);
                            add_to_panel(cb, s.x, s.y, s.w, rh);
                            if (auto* st = cb->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CheckedState")))
                            {
                                *st = 0;   // seeded unchecked; a click flips it -> poll fires the id
                            }
                            Engine::ParamsSetIsChecked chk{false};
                            Engine::call(cb, L"SetIsChecked", chk);
                            m_panel_rows.push_back({cb, it.id, false, nullptr, flat_card});
                        }
                    }
                    continue;
                }
                // toggle row = a palworld.gg pill. The pill CARD (dim off / brighter + a teal
                // ring on) is a full-cell Image, drawn first (behind). Icon + name + count go
                // on top HitTestInvisible, and a full-cell invisible CheckBox (added last,
                // catches the click) drives the toggle poll. In the menu the pill reflects the
                // STAGED state -- the map only changes on Apply.
                const bool row_on = m_menu_open ? stage_on(it.id) : is_layer_on(it.id);
                UObject* pill_card = nullptr;
                {
                    FStaticConstructObjectParameters bp{image_class, target};
                    if (UObject* card = UObjectGlobals::StaticConstructObject(bp))
                    {
                        Style::make_pill_bg(card, row_on);
                        Engine::ParamsSetColorAndOpacity w{{1.0f, 1.0f, 1.0f, 1.0f}};   // let the brush colours show
                        Engine::call(card, L"SetColorAndOpacity", w);
                        Engine::ParamsSetVisibility cv{Engine::Vis_HitTestInvisible};
                        Engine::call(card, L"SetVisibility", cv);
                        add_to_panel(card, s.x, s.y, s.w, rh);
                        pill_card = card;
                    }
                }
                // icon (or colour swatch) at the pill's left
                {
                    FStaticConstructObjectParameters sp{image_class, target};
                    if (UObject* sw = UObjectGlobals::StaticConstructObject(sp))
                    {
                        UObject* tex = m_icons_ready.load(std::memory_order_acquire) ? layer_texture(it.icon)
                                                                                     : nullptr;
                        if (tex)
                        {
                            Engine::ParamsSetBrushFromTexture b{tex, false};
                            Engine::call(sw, L"SetBrushFromTexture", b);
                            Style::make_image(sw, 16.0);
                            Engine::ParamsSetColorAndOpacity c{Style::icon_is_glyph(it.icon)
                                                                  ? Engine::FLinearColor_{it.r, it.g, it.b, 1.0f}
                                                                  : Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}};
                            Engine::call(sw, L"SetColorAndOpacity", c);
                        }
                        else
                        {
                            Style::make_round(sw, 8.0);
                            Engine::ParamsSetColorAndOpacity c{{it.r, it.g, it.b, 1.0f}};
                            Engine::call(sw, L"SetColorAndOpacity", c);
                        }
                        Engine::ParamsSetVisibility sv{Engine::Vis_HitTestInvisible};
                        Engine::call(sw, L"SetVisibility", sv);
                        add_to_panel(sw, s.x + 6, s.y + (rh - 16.0) / 2.0, 16.0, 16.0);
                    }
                }
                // name (fills the middle) + count (right), both HitTestInvisible.
                // Layers with a real "collected" state show found/total (e.g. Effigies 12/407,
                // Fast Travel 22/174); everything else shows a plain total.
                const int found = layer_found(it.id);
                // An off live-actor layer is never scanned (live_objects), so it has no count.
                const bool unscanned = !is_layer_on(it.id) &&
                                       (it.id == kEggLayer || it.id == kDungeonLayer ||
                                        it.id == kBossDungeonLayer || it.id == kSchematicLayer ||
                                        it.id == kLuckyLayer);
                const std::wstring cs =
                    (found >= 0)  ? std::to_wstring(found) + L"/" + std::to_wstring(layer_total(it.id))
                    : unscanned ? std::wstring(L"-")
                                  : std::to_wstring(layer_count(it.id));
                const double countW = 8.0 + 7.0 * static_cast<double>(cs.size());
                const double nameX = s.x + 26.0;
                const double nameW = s.x + s.w - countW - 6.0 - nameX;
                if (UObject* lbl = add_label(it.label, nameX, s.y + 7, (nameW > 12.0 ? nameW : 12.0), 11,
                                             Style::kAccentR, Style::kAccentG, Style::kAccentB, 1.0f))
                {
                    Engine::ParamsSetClipping clip{1};   // EWidgetClipping::ClipToBounds
                    Engine::call(lbl, L"SetClipping", clip);
                    // Capture the two dynamic headers so a pick can retext them in place.
                    if (it.id == kEffigyLayer)
                    {
                        m_relic_name_lbl = lbl;
                    }
                    else if (it.id == kPalSpeciesLayer)
                    {
                        m_pal_name_lbl = lbl;
                    }
                }
                if (UObject* num = add_label(cs.c_str(), s.x + s.w - countW - 6.0, s.y + 8, countW, 9, 0.66f,
                                             0.74f, 0.88f, 1.0f))
                {
                    Engine::ParamsSetJustification jr{2};   // ETextJustify::Right
                    Engine::call(num, L"SetJustification", jr);
                }
                // invisible full-cell click target on top -- drives the toggle poll
                {
                    FStaticConstructObjectParameters cbp{cb_class, target};
                    if (UObject* cb = UObjectGlobals::StaticConstructObject(cbp))
                    {
                        Style::make_checkbox_clear(cb);
                        Engine::ParamsSetVisibility v{Engine::Vis_Visible};
                        Engine::call(cb, L"SetVisibility", v);
                        add_to_panel(cb, s.x, s.y, s.w, rh);
                        if (auto* st = cb->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CheckedState")))
                        {
                            *st = row_on ? 1 : 0;   // ECheckBoxState::Checked
                        }
                        Engine::ParamsSetIsChecked chk{row_on};
                        Engine::call(cb, L"SetIsChecked", chk);
                        m_panel_rows.push_back({cb, it.id, row_on, nullptr, pill_card});
                    }
                }
            }
            Output::send<LogLevel::Default>(STR("[Lodestone] panel laid out: {} rows ({})\n"),
                                            m_panel_rows.size(), modal ? L"modal" : L"launcher");
            // These rows are brand new -- their distance column is empty until filled. Every
            // path that rebuilds rows comes through here, so this keeps the readout alive.
            refresh_nearest();
        }

        // The CLOSED launcher: a single cog button, top-right of the open map. Replaces the
        // old "Configure map" text button so the entry point feels part of the map. Clicking
        // it (or F5) opens the config popup via the existing kMenuOpen click path. The cog is
        // the Unicode gear glyph U+2699 in tehAon amber on a bordered backing; if the game
        // font lacks the glyph it shows a box (the drawn-cog fallback is the follow-up).
        auto render_launcher_cog(UClass* image_class, UClass* cb_class) -> void
        {
            const double size = g_menu_btn_size;
            // Top-right point anchor, aligned to its right edge, grows leftward -- same idiom
            // as the full panel. X/Y push the button in from the corner.
            {
                Engine::ParamsSetAnchors anch{1, 0, 1, 0};
                Engine::call(m_panel_slot, L"SetAnchors", anch);
                Engine::ParamsSetAlignment align{{1.0, 0.0}};
                Engine::call(m_panel_slot, L"SetAlignment", align);
                Engine::ParamsSetOffsets offs{static_cast<float>(-(kPanelMargin + g_menu_btn_x)),
                                              static_cast<float>(kPanelMargin + g_menu_btn_y),
                                              static_cast<float>(size), static_cast<float>(size)};
                Engine::call(m_panel_slot, L"SetOffsets", offs);
            }
            auto add = [&](UObject* w, double x, double y, double w_, double h_) -> UObject* {
                Engine::ParamsAddChildToCanvas a{w, nullptr};
                if (!Engine::call(m_panel_canvas, L"AddChildToCanvas", a) || !a.ReturnValue)
                {
                    return nullptr;
                }
                Engine::ParamsSetAlignment al{{0.0, 0.0}};
                Engine::call(a.ReturnValue, L"SetAlignment", al);
                Engine::ParamsSetAutoSize aut{false};
                Engine::call(a.ReturnValue, L"SetAutoSize", aut);
                Engine::ParamsSetSize sz{{w_, h_}};
                Engine::call(a.ReturnValue, L"SetSize", sz);
                Engine::ParamsSetPosition p{{x, y}};
                Engine::call(a.ReturnValue, L"SetPosition", p);
                return a.ReturnValue;
            };
            // backing: dark navy rounded square with a thin amber border
            {
                FStaticConstructObjectParameters bp{image_class, m_panel_canvas};
                if (UObject* bg = UObjectGlobals::StaticConstructObject(bp))
                {
                    Style::make_round(bg, 12.0, 2.0, Style::kAccentR, Style::kAccentG, Style::kAccentB, 0.9f);
                    Engine::ParamsSetColorAndOpacity c{{0.055f, 0.098f, 0.16f, 0.96f}};
                    Engine::call(bg, L"SetColorAndOpacity", c);
                    Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                    Engine::call(bg, L"SetVisibility", v);
                    add(bg, 0, 0, size, size);
                }
            }
            // Drawn cog (font-independent): 8 amber tooth squares, an amber disc on top,
            // then a navy hole -> reads as a gear ring. The U+2699 glyph is absent from
            // Palworld's font (it drew the .notdef box), so we draw the cog ourselves.
            {
                const double cx = size / 2.0, cy = size / 2.0;
                const Engine::FLinearColor_ amber{Style::kAccentR, Style::kAccentG, Style::kAccentB, 1.0f};
                auto disc_shape = [&](double x, double y, double d, const Engine::FLinearColor_& col) {
                    FStaticConstructObjectParameters sp{image_class, m_panel_canvas};
                    if (UObject* w = UObjectGlobals::StaticConstructObject(sp))
                    {
                        Style::make_round(w, d / 2.0);
                        Engine::ParamsSetColorAndOpacity c{col};
                        Engine::call(w, L"SetColorAndOpacity", c);
                        Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                        Engine::call(w, L"SetVisibility", v);
                        add(w, x, y, d, d);
                    }
                };
                const double tooth = size * 0.22, tr = size * 0.34;
                for (int i = 0; i < 8; ++i)
                {
                    const double ang = i * (3.14159265358979323846 / 4.0);
                    FStaticConstructObjectParameters tp{image_class, m_panel_canvas};
                    if (UObject* t = UObjectGlobals::StaticConstructObject(tp))
                    {
                        Style::make_round(t, 2.0);   // slightly rounded square tooth
                        Engine::ParamsSetColorAndOpacity c{amber};
                        Engine::call(t, L"SetColorAndOpacity", c);
                        Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                        Engine::call(t, L"SetVisibility", v);
                        add(t, cx + tr * std::cos(ang) - tooth / 2.0, cy + tr * std::sin(ang) - tooth / 2.0,
                            tooth, tooth);
                    }
                }
                disc_shape(cx - size * 0.28, cy - size * 0.28, size * 0.56, amber);            // outer disc
                disc_shape(cx - size * 0.12, cy - size * 0.12, size * 0.24, {0.055f, 0.098f, 0.16f, 1.0f});  // hole
            }
            // invisible full-cell click target -> kMenuOpen (opens the popup on click)
            {
                FStaticConstructObjectParameters cbp{cb_class, m_panel_canvas};
                if (UObject* cb = UObjectGlobals::StaticConstructObject(cbp))
                {
                    Style::make_checkbox_clear(cb);
                    Engine::ParamsSetVisibility v{Engine::Vis_Visible};
                    Engine::call(cb, L"SetVisibility", v);
                    add(cb, 0, 0, size, size);
                    if (auto* stp = cb->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CheckedState")))
                    {
                        *stp = 0;
                    }
                    Engine::ParamsSetIsChecked chk{false};
                    Engine::call(cb, L"SetIsChecked", chk);
                    m_panel_rows.push_back({cb, kMenuOpen, false, nullptr, nullptr});
                }
            }
            Output::send<LogLevel::Default>(STR("[Lodestone] panel laid out: cog launcher\n"));
        }

        // Push the computed distances into the panel's distance column.
        //
        // Separate from compute_nearest because the two have different lifetimes: the
        // numbers are known as soon as the player is located (during place_dots),
        // but the widgets to show them in may not exist yet -- build_panel runs later
        // in the same tick, and rebuilds whenever the map screen is recreated. So
        // this is called after both, and again after any panel rebuild.
        auto refresh_nearest() -> void
        {
            if (!m_have_player || !panel_live())
            {
                return;
            }
            for (auto& row : m_panel_rows)
            {
                if (!row.dist)
                {
                    continue;
                }
                auto it = m_nearest.find(row.layer_id);
                // A layer with no reachable node gets a dash, not a blank: blank
                // reads as "still loading", a dash reads as "none of these left".
                const std::wstring text = (it == m_nearest.end()) ? L"--" : nearest_text(it->second);
                Engine::ParamsSetText st{FText(text.c_str())};
                Engine::call(row.dist, L"SetText", st);
            }
        }

        // Apply queued toggles once the debounce settles (see m_pending_layers). Runs
        // every tick; a dense layer's churn now happens once per burst, not once per click.
        auto drain_pending_apply() -> void
        {
            if (!m_apply_pending || std::chrono::steady_clock::now() < m_apply_at)
            {
                return;
            }
            m_apply_pending = false;
            std::sort(m_pending_layers.begin(), m_pending_layers.end());
            m_pending_layers.erase(std::unique(m_pending_layers.begin(), m_pending_layers.end()),
                                   m_pending_layers.end());
            // A layer turned ON with no dots yet (bounded pool) needs a re-place; else just
            // flip visibility on its existing range. Empty set = a category fold only.
            bool need_replace = false;
            for (int id : m_pending_layers)
            {
                if (is_layer_on(id) && m_layer_ranges.find(id) == m_layer_ranges.end())
                {
                    need_replace = true;
                    break;
                }
            }
            if (need_replace)
            {
                m_placed = false;   // tick re-runs place_dots with the new on-set
            }
            else if (!m_pending_layers.empty())
            {
                apply_layers(m_pending_layers);
            }
            m_pending_layers.clear();
            m_panel_relayout = true;   // redraw pill highlights / apply fold state
        }

        // Poll checkbox states; on change, update toggle + layer visibility.
        auto poll_panel() -> void
        {
            if (!panel_live())
            {
                return;   // no panel this tick (map base rebuilding): nothing to read
            }
            bool changed = false;
            int failed = 0, polled = 0;
            for (auto& row : m_panel_rows)
            {
                if (!row.checkbox)
                {
                    ++failed;
                    continue;
                }
                Engine::ParamsIsChecked p{};
                if (!Engine::call(row.checkbox, L"IsChecked", p))
                {
                    ++failed;
                    continue;
                }
                ++polled;
                // UCheckBox::IsChecked() reads the Slate widget when it exists and
                // silently falls back to the CheckedState property otherwise -- and
                // build_panel seeds that property itself. So a dead Slate widget
                // returns our own seed forever and every toggle looks like no
                // change. Compare the two: if they ever disagree, that is the bug.
                if (m_poll_log_budget > 0)
                {
                    if (auto* st = row.checkbox->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CheckedState")))
                    {
                        const bool prop_checked = (*st == 1);
                        if (prop_checked != p.ReturnValue)
                        {
                            --m_poll_log_budget;
                            Output::send<LogLevel::Warning>(
                                STR("[Lodestone] checkbox {} disagrees: IsChecked={} CheckedState={}\n"),
                                row.layer_id, p.ReturnValue, prop_checked);
                        }
                    }
                }
                if (m_panel_first_poll)
                {
                    // build_panel already seeds each checkbox from is_layer_on(), so
                    // the widget mirrors our state here -- adopt it and move on.
                    row.last_checked = p.ReturnValue;
                    continue;
                }
                if (p.ReturnValue != row.last_checked)
                {
                    row.last_checked = p.ReturnValue;
                    // Menu controls (launcher / Apply / Cancel / letter-filter) change the
                    // ROW SET, so they rebuild the panel -- which destroys the widgets this
                    // loop is iterating -- and must return right after.
                    if (handle_menu_ctrl(row.layer_id))
                    {
                        m_panel_relayout = true;
                        return;
                    }
                    // Pal / effigy PICKS only change a highlight (+ a header label), never
                    // the row set, so recolour in place -- NO rebuild (rebuilding on every
                    // pick crashed the game). Still return: we handled the click.
                    if (handle_pal_pick(row.layer_id) || handle_relic_pick(row.layer_id))
                    {
                        update_selection_visuals();
                        return;
                    }
                    // A real layer toggle. The map only changes on Apply, so edit the STAGED
                    // copy here; the pill recolours in place after the loop (no rebuild).
                    m_stage_layer_on[row.layer_id] = p.ReturnValue;
                    changed = true;
                }
            }
            if (m_panel_first_poll)
            {
                m_panel_first_poll = false;
            }
            if (changed)
            {
                update_selection_visuals();   // recolour staged pills in place; map changes only on Apply
            }
            // One-time census: if the row count is wrong, or IsChecked cannot be
            // called at all, no toggle can ever be seen and everything downstream
            // is a red herring.
            if (!m_logged_poll)
            {
                m_logged_poll = true;
                Output::send<LogLevel::Default>(STR("[Lodestone] panel poll: {} rows, {} readable, {} unreadable\n"),
                                                m_panel_rows.size(), polled, failed);
            }
            poll_categories();
        }

        // Fold/unfold. A change rebuilds the panel, which destroys every widget
        // m_panel_rows and m_panel_cats point at -- so it must not happen inside a
        // poll loop. Flag it and let tick() run the relayout between polls.
        auto poll_categories() -> void
        {
            for (auto& cat : m_panel_cats)
            {
                if (!cat.checkbox)
                {
                    continue;
                }
                Engine::ParamsIsChecked p{};
                if (!Engine::call(cat.checkbox, L"IsChecked", p) || p.ReturnValue == cat.last_checked)
                {
                    continue;
                }
                cat.last_checked = p.ReturnValue;
                m_cat_open[cat.key] = p.ReturnValue;
                // Accordion: opening a category collapses every other, so only one
                // category's rows show at a time and the menu can't outgrow the screen.
                if (p.ReturnValue)
                {
                    for (auto& other : m_panel_cats)
                    {
                        if (other.key != cat.key)
                        {
                            m_cat_open[other.key] = false;
                        }
                    }
                }
                save_settings();
                // Debounce the relayout too (empty pending set = fold only), so smashing a
                // category header can't storm layout_panel either.
                m_apply_pending = true;
                m_apply_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                return;   // stop reading this frame; the fold applies after the settle
            }
        }

        // Pointer-safe liveness: is the exact object we cached still alive at the
        // object-array slot it occupied when cached? Uses the captured index, so it
        // NEVER dereferences the (possibly freed) pointer. The compass/minimap cache
        // widgets that are children of WBP_PlayerUI, which Palworld rebuilds on map
        // close / fast-travel / world stream -- killing our canvas. A reflected write
        // into the dead widget's REUSED memory does not fault, so the SEH backstop
        // cannot catch it; it silently corrupts the heap and crashes frames later (the
        // "closed while not even on the map" crash). Gate every cached-HUD write on this.
        static auto slot_live(UObject* cached, int32_t idx) -> bool
        {
            if (!cached || idx < 0)
            {
                return false;
            }
            FUObjectItem* item = FUObjectArray::IndexToObject(idx);
            if (!item || !FUObjectArray::IsValid(item, /*bEvenIfPendingKill=*/false))
            {
                return false;
            }
            return item->GetUObject() == cached;
        }

        // Drop the compass caches WITHOUT touching the (dead) widgets -- pointer writes
        // only, safe after the HUD that owned them was destroyed.
        // ---- In-world marker (WorldMarker) -------------------------------------------
        // A full-screen canvas on the HUD; each target's 3-D point is projected with UMG's
        // own WidgetLayoutLibrary::ProjectWorldLocationToWidgetPosition every frame, so the
        // icon sits on the spot (height included). Behind the camera = hidden (the compass
        // covers that). Slot 0 = tracked Pal, the rest = nearby items (refresh_world_items).
        struct ParamsProjectToWidget
        {
            UObject* PlayerController{};       // 0x00
            Engine::FVector_ WorldLocation{};  // 0x08
            Engine::FVector2D_ ScreenPosition{};   // 0x20
            bool bPlayerViewportRelative{};    // 0x30
            bool ReturnValue{};                // 0x31
        };
        struct WorldMark
        {
            UObject* icon = nullptr;
            UObject* icon_slot = nullptr;
            UObject* label = nullptr;
            UObject* label_slot = nullptr;
            const wchar_t* cur_icon = nullptr;
            Engine::FLinearColor_ cur_color{};
            bool drawn = false;    // the brush shows cur_icon / cur_color
            bool styled = false;   // ... with its texture (else a plain disc, retried)
            std::chrono::steady_clock::time_point next_style{};
            std::wstring cur_text;
            bool shown = false;
            bool label_shown = false;
            UObject* halo = nullptr;       // tracked Pal only: the glow behind a real one
            UObject* halo_slot = nullptr;
            bool halo_shown = false;
            int cur_kind = -2;             // kind the colours were set for (-2 = not set yet)
            double size = 0.0;             // icon size last pushed
            UObject* arrow = nullptr;      // shown only while the marker is on the ring
            UObject* arrow_slot = nullptr;
            bool arrow_styled = false;
            bool arrow_shown = false;
            float sx = 0.0f, sy = 0.0f;    // last position, arrow angle and place pushed
            double angle = 0.0;
            bool off = false;
            uint64_t key = 0;      // the item in this slot (0 = free)
        };
        UObject* m_wm_canvas = nullptr;
        int32_t m_wm_canvas_idx = -1;
        std::wstring m_wm_root_name;
        static constexpr double kArrowPx = 20.0;
        static constexpr double kHaloPx = 76.0;
        static constexpr Engine::FLinearColor_ kArrowColor{1.0f, 0.82f, 0.15f, 1.0f};
        // How the tracked Pal's marker looks, so a real one cannot be taken for a spot where
        // one might spawn (Kenny 11-29: "some red flashing or something"). kind = its
        // TrackKind; -1 = any other marker.
        static auto kind_color(int kind, const Engine::FLinearColor_& other) -> Engine::FLinearColor_
        {
            return kind == TrackLive         ? Engine::FLinearColor_{1.0f, 0.10f, 0.06f, 1.0f}
                   : kind == TrackRemembered ? Engine::FLinearColor_{1.0f, 0.50f, 0.08f, 1.0f}
                                             : other;
        }
        // 0..1 and back once a second, smoothly.
        static auto pulse(std::chrono::steady_clock::time_point now) -> double
        {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
            return 0.5 - 0.5 * std::cos(static_cast<double>(ms % 1000) / 1000.0 * 2.0 * OffScreen::kPi);
        }
        size_t m_wm_arrows = 0;   // markers on the ring right now
        static constexpr int kFocusSlot = 1 + kWorldItemSlots;
        WorldMark m_wm[kFocusSlot + 1];
        std::vector<WorldItems::Item> m_world_items;   // what the item slots show
        std::chrono::steady_clock::time_point m_next_world_items{};
        std::chrono::steady_clock::time_point m_next_world_items_log{};
        std::chrono::steady_clock::time_point m_next_wm_scan{};
        UObject* m_wll = nullptr;   // Default__WidgetLayoutLibrary
        int m_wll_ok = -1;          // -1 unchecked, 0 layout mismatch (never call), 1 ok

        // ---- Focus mode (F3). One target: everything else leaves the compass, the minimap
        // and the screen (the big map keeps its icons), except a REAL tracked Pal, which
        // always beats a place (Kenny 11-29). Game thread, or the fallback driver under the
        // state lock, like the rest of the HUD.
        struct FocusTarget
        {
            bool on = false;
            int layer = 0;
            double x = 0.0, y = 0.0, z = 0.0;
            bool has_z = false;
            const wchar_t* icon = nullptr;
            Engine::FLinearColor_ color{1.0f, 1.0f, 1.0f, 1.0f};
            std::wstring name;
            int effigy = -1, note = -1;    // index in kEffigies / kNotes: done once collected
            // A live actor (a Pal, an egg): followed while it is loaded, remembered where it
            // was last seen when it is not. obj is only touched after slot_live.
            bool moves = false;
            UObject* obj = nullptr;
            int32_t idx = -1;
            std::wstring species;          // species_key, Pals only
            std::chrono::steady_clock::time_point last_seen{};
            std::chrono::steady_clock::time_point near_since{};   // missing while we are this close
            bool passed = false;           // been to the way in (Focus::passed_way_in)
            // A hunting ground: what to catch there, as of m_hunt_version hunt_version, and
            // whether we are close enough for "Pals: under N caught" to show next to it.
            std::vector<Hunt::Found> hunt;
            int hunt_version = 0;
            bool hunt_near = false;
        };
        FocusTarget m_focus;
        bool m_focus_loaded = false;
        std::vector<Focus::WayIn> m_ways_in;
        std::chrono::steady_clock::time_point m_next_focus{};
        std::wstring m_focus_msg;          // shown for a few seconds, focused or not
        std::chrono::steady_clock::time_point m_focus_msg_until{};
        UObject* m_focus_label = nullptr;  // a child of m_wm_canvas
        UObject* m_focus_label_slot = nullptr;
        std::wstring m_focus_text;
        bool m_focus_label_shown = false;
        std::chrono::steady_clock::time_point m_next_focus_text{};
        UObject* m_focus_ring = nullptr;   // marks it on the big map; a child of m_layer_canvas
        int32_t m_focus_ring_idx = -1;
        UObject* m_focus_ring_slot = nullptr;
        UObject* m_focus_ring_parent = nullptr;   // only compared
        bool m_focus_ring_shown = false;
        int m_mouse_ok = -1;               // -1 unchecked, 0 layout mismatch (never call), 1 ok
        static constexpr auto kFocusGone = std::chrono::seconds(4);

        // Where the focus points right now: the way in until you have been there.
        struct FocusAim
        {
            double x, y, z;
            bool has_z, way_in;
        };
        auto focus_way_in() const -> const Focus::WayIn*
        {
            return m_focus.on && !m_focus.moves ? Focus::find_way_in(m_ways_in, m_focus.x, m_focus.y) : nullptr;
        }
        auto focus_aim() const -> FocusAim
        {
            const Focus::WayIn* w = focus_way_in();
            if (w && !m_focus.passed)
            {
                return {w->x, w->y, w->z, true, true};
            }
            return {m_focus.x, m_focus.y, m_focus.z, m_focus.has_z, false};
        }
        // May the tracked Pal's own marker show? Not over a focused Pal of that layer: that
        // is usually the same one, drawn twice.
        auto focus_allows_tracked() const -> bool
        {
            return !m_focus.on ||
                   (m_track_kind != TrackSpawn && !(m_focus.moves && m_focus.layer == kPalSpeciesLayer));
        }
        // At a focused hunting ground the Pals to catch are the point of being there.
        auto focus_allows_catch() const -> bool
        {
            return !m_focus.on || (m_focus.layer == kHuntLayer && m_focus.hunt_near);
        }
        auto hud_shows(int layer) const -> bool
        {
            if (!m_focus.on)
            {
                return is_layer_on(layer);
            }
            return layer == kWaypointLayer || (layer == kCatchLayer && is_layer_on(layer) && focus_allows_catch()) ||
                   (layer == kPalSpeciesLayer && is_layer_on(layer) && focus_allows_tracked());
        }

        auto focus_say(std::wstring text) -> void
        {
            Output::send<LogLevel::Default>(STR("[Lodestone] focus: {}\n"), text);
            m_focus_msg = std::move(text);
            m_focus_msg_until = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            m_next_focus_text = {};
        }

        auto ways_in_path() const -> std::wstring
        {
            const std::wstring p = settings_path();
            const auto slash = p.find_last_of(L"\\/");
            return slash == std::wstring::npos ? std::wstring{} : p.substr(0, slash + 1) + L"ways_in.txt";
        }

        // Is this Pal still something to go to? Alive = wild and living; Gone = dead or
        // owned; Unknown = could not be read. `species` is filled in unless Unknown.
        enum class PalState
        {
            Unknown,
            Gone,
            Alive
        };
        auto pal_state(UObject* c, std::wstring& id) -> PalState
        {
            const SaveParamOffsets& off = save_param_offsets();
            if (off.character_id < 0)
            {
                return PalState::Unknown;
            }
            auto** comp = c->GetValuePtrByPropertyNameInChain<UObject*>(STR("CharacterParameterComponent"));
            if (!comp || !*comp)
            {
                return PalState::Unknown;
            }
            auto** indiv = (*comp)->GetValuePtrByPropertyNameInChain<UObject*>(STR("IndividualParameter"));
            if (!indiv || !*indiv)
            {
                return PalState::Unknown;
            }
            const auto* save = (*indiv)->GetValuePtrByPropertyNameInChain<uint8_t>(STR("SaveParameter"));
            if (!save)
            {
                return PalState::Unknown;
            }
            id = reinterpret_cast<const FName*>(save + off.character_id)->ToString();
            Engine::ParamsIsRarePal dead{};
            const bool gone = !is_wild(*indiv) || (Engine::call(*indiv, L"IsDead", dead) && dead.ReturnValue);
            return gone ? PalState::Gone : PalState::Alive;
        }
        static auto is_pal_layer(int layer) -> bool
        {
            return layer == kPalSpeciesLayer || layer == kCatchLayer || layer == kLuckyLayer;
        }

        // The loaded actor of t's layer (and species, when known) nearest to t, within
        // `reach`. Fills obj, idx, position.
        auto focus_find_actor(FocusTarget& t, double reach) -> bool
        {
            std::vector<LiveCand> cands;
            if (t.layer == kPalSpeciesLayer)
            {
                // Sightings keep no object-array slot; the Pal list they came from does.
                std::vector<UObject*> seen;
                for (const auto& sight : m_sights)
                {
                    if (sight.live)
                    {
                        seen.push_back(sight.actor);
                    }
                }
                std::lock_guard<std::mutex> lock(m_live_mx);
                for (const auto& c : m_live_cands[kLivePal])
                {
                    if (std::find(seen.begin(), seen.end(), c.obj) != seen.end())
                    {
                        cands.push_back(c);
                    }
                }
            }
            else if (const auto it = m_live_items.find(t.layer); it != m_live_items.end())
            {
                cands = it->second;
            }
            double best = reach;
            bool found = false;
            const double tx = t.x, ty = t.y;
            for (const auto& c : cands)
            {
                double x = 0, y = 0, z = 0;
                if (!slot_live(c.obj, c.idx) || !Engine::actor_location(c.obj, x, y, z) || (x == 0.0 && y == 0.0))
                {
                    continue;
                }
                const double d = std::hypot(x - tx, y - ty);
                if (d > best)
                {
                    continue;
                }
                if (is_pal_layer(t.layer))
                {
                    std::wstring id;
                    if (pal_state(c.obj, id) != PalState::Alive ||
                        (!t.species.empty() && Collected::species_key(id) != t.species))
                    {
                        continue;
                    }
                }
                best = d;
                found = true;
                t.obj = c.obj;
                t.idx = c.idx;
                t.x = x;
                t.y = y;
                t.z = z;
                t.has_z = true;
            }
            return found;
        }

        // Name, icon and height of something that stays put, from its position. The HUD
        // only passes on what it draws, which is not always the height or the type.
        auto focus_details(FocusTarget& t) -> void
        {
            auto at = [&](double x, double y) { return std::abs(x - t.x) < 2.0 && std::abs(y - t.y) < 2.0; };
            auto height = [&](int32_t z) {
                t.has_z = z != INT32_MIN;
                t.z = t.has_z ? z : 0.0;
            };
            if (t.layer == kEffigyLayer)
            {
                for (size_t i = 0; i < std::size(Data::kEffigies); ++i)
                {
                    if (at(Data::kEffigies[i].x, Data::kEffigies[i].y))
                    {
                        const int type = i < Data::kEffigyTypeCount ? Data::kEffigyType[i] : 0;
                        t.effigy = static_cast<int>(i);
                        height(Data::kEffigyZ[i]);
                        if (type < Data::kRelicTypeCount)
                        {
                            t.icon = Data::kRelicTypeIcon[type];
                            t.name = std::wstring(Data::kRelicTypeName[type]) + L" effigy";
                        }
                        break;
                    }
                }
            }
            else if (t.layer == kNoteLayer)
            {
                for (size_t i = 0; i < std::size(Data::kNotes); ++i)
                {
                    if (at(Data::kNotes[i].x, Data::kNotes[i].y))
                    {
                        t.note = static_cast<int>(i);
                        t.icon = Data::kNoteIcon;
                        height(Data::kNoteZ[i]);
                        break;
                    }
                }
            }
            else if (t.layer >= 0 && static_cast<size_t>(t.layer) < std::size(Data::kLayers))
            {
                const auto& layer = Data::kLayers[t.layer];
                t.icon = layer.icon;
                t.color = {Style::srgb8(layer.r), Style::srgb8(layer.g), Style::srgb8(layer.b), 1.0f};
                for (size_t i = 0; i < layer.count && i < Data::kLayerZ[t.layer].count; ++i)
                {
                    if (at(layer.points[i].x, layer.points[i].y))
                    {
                        height(Data::kLayerZ[t.layer].z[i]);
                        break;
                    }
                }
            }
            else if (t.layer == kHuntLayer)
            {
                t.icon = kHuntIcon;
                t.color = kHuntColor;
                for (const auto& stop : m_hunt_stops)
                {
                    if (at(stop.x, stop.y))
                    {
                        t.z = stop.z;
                        t.has_z = true;
                        break;
                    }
                }
            }
            else if (t.layer == kPalSpeciesLayer)
            {
                t.name = display_name(g_track_pal) + L" spawn";
                for (const auto& p : m_track_pts)
                {
                    if (at(p.x, p.y))
                    {
                        t.z = p.z;
                        t.has_z = true;
                        break;
                    }
                }
            }
            else if (const auto z = m_poi_z.find(track_key(t.x, t.y)); z != m_poi_z.end())
            {
                t.z = z->second;
                t.has_z = true;
            }
            if (t.name.empty())
            {
                t.name = t.layer == kWaypointLayer ? std::wstring(L"Waypoint") : world_item_name(t.layer);
            }
            if (!t.icon)
            {
                t.icon = kWaypointIcon;
                t.color = kWaypointColor;
            }
        }

        auto focus_start(FocusTarget t) -> void
        {
            const auto now = std::chrono::steady_clock::now();
            t.on = true;
            t.last_seen = now;
            // A Pal has walked on since the scan that placed its marker. For a tracked Pal's
            // spawn spot this also means: a real one standing there is the target.
            if (focus_find_actor(t, is_pal_layer(t.layer) ? 3000.0 : 500.0))
            {
                // Dungeon mouths and schematic towers are actors too, but stay put.
                t.moves = is_pal_layer(t.layer) || t.layer == kEggLayer;
                std::wstring id;
                if (is_pal_layer(t.layer) && pal_state(t.obj, id) != PalState::Unknown)
                {
                    t.species = Collected::species_key(id);
                    t.name = display_name(id);
                }
                if (!t.moves)
                {
                    t.obj = nullptr;
                    t.idx = -1;
                }
            }
            else if (t.layer == kPalSpeciesLayer)
            {
                for (const auto& sight : m_sights)   // out of range, but a real one
                {
                    if (std::hypot(sight.x - t.x, sight.y - t.y) < 500.0)
                    {
                        t.moves = true;
                        t.x = sight.x;
                        t.y = sight.y;
                        t.z = sight.z;
                        t.has_z = true;
                        t.last_seen = sight.last_seen;
                        t.species = Collected::species_key(g_track_pal);
                        t.name = display_name(g_track_pal);
                        break;
                    }
                }
            }
            else if (is_pal_layer(t.layer))
            {
                t.moves = true;   // not loaded right now: looked for, and dropped if it stays away
            }
            focus_details_if_fixed(t);
            m_focus = std::move(t);
            m_next_compass_recompute = {};
            m_next_focus = {};
            g_wp_on = !m_focus.moves;
            if (g_wp_on)
            {
                g_wp_x = m_focus.x;
                g_wp_y = m_focus.y;
                g_wp_z = m_focus.has_z ? m_focus.z : 1.0e9;
                g_wp_layer = m_focus.layer;
            }
            save_settings();
            focus_say(L"Focused on " + m_focus.name + L" (F3 to stop)");
        }
        auto focus_details_if_fixed(FocusTarget& t) -> void
        {
            if (!t.moves)
            {
                focus_details(t);
            }
            else if (t.name.empty())
            {
                t.name = world_item_name(t.layer);
            }
            if (!t.icon)
            {
                t.icon = kWaypointIcon;
                t.color = kWaypointColor;
            }
        }

        auto focus_end(const std::wstring& why) -> void
        {
            m_focus = FocusTarget{};
            m_next_compass_recompute = {};
            g_wp_on = false;
            save_settings();
            focus_say(why);
        }

        // Every frame: follow a moving target. 4 times a second: is it done, gone, or is
        // the way in behind us?
        auto tick_focus() -> void
        {
            const auto now = std::chrono::steady_clock::now();
            if (!m_focus_loaded)
            {
                m_focus_loaded = true;
                if (const auto path = ways_in_path(); !path.empty())
                {
                    std::wifstream f(path.c_str());
                    if (f)
                    {
                        m_ways_in = Focus::read_ways_in(f);
                        Output::send<LogLevel::Default>(STR("[Lodestone] focus: {} saved way(s) in loaded\n"),
                                                        m_ways_in.size());
                    }
                }
                if (g_wp_on)
                {
                    FocusTarget t;
                    t.on = true;
                    t.layer = static_cast<int>(g_wp_layer);
                    t.x = g_wp_x;
                    t.y = g_wp_y;
                    t.has_z = g_wp_z < 1.0e8;
                    t.z = t.has_z ? g_wp_z : 0.0;
                    focus_details(t);
                    m_focus = std::move(t);
                }
            }
            tick_hunt(now);
            FocusTarget& t = m_focus;
            if (!t.on)
            {
                return;
            }
            if (t.obj)
            {
                double x = 0, y = 0, z = 0;
                if (slot_live(t.obj, t.idx) && Engine::actor_location(t.obj, x, y, z) && !(x == 0.0 && y == 0.0))
                {
                    t.x = x;
                    t.y = y;
                    t.z = z;
                    t.has_z = true;
                    t.last_seen = now;
                }
                else
                {
                    t.obj = nullptr;
                    t.idx = -1;
                    t.near_since = {};
                }
            }
            if (now < m_next_focus)
            {
                return;
            }
            m_next_focus = now + std::chrono::milliseconds(250);
            if (m_collected_known &&
                ((t.effigy >= 0 && m_collected.contains(Collected::guid_key(Data::kEffigies[t.effigy].guid))) ||
                 (t.note >= 0 && m_collected.contains(Collected::fold(Data::kNotes[t.note].row)))))
            {
                focus_end(L"Got it: " + t.name);
                return;
            }
            if (t.layer == kHuntLayer && t.hunt_version != m_hunt_version)
            {
                // Worked out for this spot, not looked up: the stop itself may have moved on.
                t.hunt_version = m_hunt_version;
                t.hunt = Hunt::Grid(m_hunt, m_hunt_want).at(t.x, t.y);
                if (t.hunt.empty())
                {
                    focus_end(L"Hunting ground: nothing you still need is likely here");
                    return;
                }
            }
            if (t.layer == kChestLayer)
            {
                const int spot = chest_spot(t.x, t.y, t.has_z ? t.z : 0.0);
                if (spot >= 0 && m_chests.gone(spot))
                {
                    focus_end(t.name + L": looted or not there");
                    return;
                }
            }
            if (t.layer == kPalSpeciesLayer && !t.moves && track_cleared(t.x, t.y, now))
            {
                focus_end(t.name + L": none here");   // the tracker ruled this spot out
                return;
            }
            std::wstring id;
            if (t.obj && is_pal_layer(t.layer) && pal_state(t.obj, id) == PalState::Gone)
            {
                focus_end(t.name + L": caught or defeated");
                return;
            }
            double px = 0, py = 0, pz = 0, yaw = 0;
            bool has_yaw = false;
            if (!player_pose(px, py, pz, yaw, has_yaw))
            {
                return;
            }
            auto away = [&](double x, double y, double z) {
                return std::sqrt((x - px) * (x - px) + (y - py) * (y - py) + (z - pz) * (z - pz));
            };
            if (t.layer == kHuntLayer)
            {
                t.hunt_near = std::hypot(t.x - px, t.y - py) < Hunt::kRadius * 1.5;
            }
            if (t.moves && !t.obj)
            {
                // Back in range is a new actor: the same species close to where it was.
                if (focus_find_actor(t, is_pal_layer(t.layer) ? kTrackSameUU : 300.0))
                {
                    t.last_seen = now;
                    t.near_since = {};
                }
                else if (now - t.last_seen > kTrackRemember)
                {
                    focus_end(t.name + L": not seen for 3 minutes");
                    return;
                }
                else if (away(t.x, t.y, t.z) > kTrackReachUU)
                {
                    t.near_since = {};
                }
                else if (t.near_since == std::chrono::steady_clock::time_point{})
                {
                    t.near_since = now;
                }
                else if (now - t.near_since > kFocusGone)
                {
                    focus_end(t.name + L": no longer there");
                    return;
                }
            }
            if (const Focus::WayIn* w = focus_way_in())
            {
                const bool passed = Focus::passed_way_in(
                    t.passed, away(w->x, w->y, w->z), away(t.x, t.y, t.has_z ? t.z : pz));
                if (passed != t.passed)
                {
                    t.passed = passed;
                    if (passed)
                    {
                        focus_say(L"This is the way in to " + t.name);
                    }
                }
            }
        }

        // F3. In game: what you look at, else the nearest marker. On the map: the icon
        // under the mouse. Again: stop (on the map, another icon switches to it).
        auto toggle_focus() -> void
        {
            if (m_map_shown)
            {
                focus_from_map();
            }
            else if (m_focus.on)
            {
                focus_end(L"Focus off");
            }
            else
            {
                focus_from_view();
            }
        }

        auto focus_from_view() -> void
        {
            double px = 0, py = 0, pz = 0, yaw = 0;
            bool has_yaw = false;
            if (!player_pose(px, py, pz, yaw, has_yaw))
            {
                return;
            }
            std::vector<FocusTarget> found;
            auto add = [&](int layer, double x, double y, double z, bool has_z, const wchar_t* icon,
                           const Engine::FLinearColor_& color) {
                FocusTarget t;
                t.layer = layer;
                t.x = x;
                t.y = y;
                t.z = z;
                t.has_z = has_z;
                t.icon = icon;
                t.color = color;
                found.push_back(std::move(t));
            };
            if (g_world_marker)
            {
                for (const auto& it : m_world_items)
                {
                    if (is_layer_on(it.layer))
                    {
                        add(it.layer, it.x, it.y, it.z, it.has_z, it.icon, {it.r, it.g, it.b, it.a});
                    }
                }
            }
            for (const auto& [id, n] : m_nearest)
            {
                if (id != kWaypointLayer && is_layer_on(id))
                {
                    add(id, n.wx, n.wy, n.wz, n.has_z, n.icon, n.color);
                }
            }
            UObject* const pc = live_mm_pc();
            const bool can_look = pc && m_wll_ok == 1 && m_wll && m_vp_w > 1.0 && m_vp_h > 1.0;
            std::vector<Focus::Choice> looked, near_me;
            for (const auto& t : found)
            {
                const double z = t.has_z ? t.z : pz;
                const double dist = std::sqrt((t.x - px) * (t.x - px) + (t.y - py) * (t.y - py) +
                                              (z - pz) * (z - pz));
                near_me.push_back({dist, 1.0e9, dist});
                Focus::Choice c{0.0, -1.0, dist};   // not on screen
                if (can_look)
                {
                    ParamsProjectToWidget pp{pc, {t.x, t.y, z + 120.0}, {}, false, false};
                    if (Engine::call(m_wll, L"ProjectWorldLocationToWidgetPosition", pp) && pp.ReturnValue &&
                        OffScreen::in_view(pp.ScreenPosition.X, pp.ScreenPosition.Y, m_vp_w, m_vp_h))
                    {
                        c.off = std::hypot(pp.ScreenPosition.X - m_vp_w / 2.0, pp.ScreenPosition.Y - m_vp_h / 2.0);
                        c.limit = m_vp_h * 0.2;
                    }
                }
                looked.push_back(c);
            }
            int pick = Focus::pick(looked);
            if (pick < 0)
            {
                pick = Focus::pick(near_me);
            }
            if (pick < 0)
            {
                focus_say(L"Nothing to focus on. Turn on a layer, or point at an icon on the map and press F3");
                return;
            }
            focus_start(std::move(found[static_cast<size_t>(pick)]));
        }

        // The mouse in the overlay canvas's own units, the ones dots are placed in. Every
        // layout is checked before the first call; a mismatch only turns this off.
        struct ParamsGeometry
        {
            alignas(16) uint8_t ReturnValue[0x40]{};
        };
        struct ParamsMouse
        {
            Engine::FVector2D_ ReturnValue{};
        };
        struct ParamsAbsoluteToLocal
        {
            alignas(16) uint8_t Geometry[0x40]{};          // 0x00
            Engine::FVector2D_ AbsoluteCoordinate{};       // 0x40
            Engine::FVector2D_ ReturnValue{};              // 0x50
        };
        auto map_mouse(double& x, double& y) -> bool
        {
            auto* wll = UObjectGlobals::StaticFindObject<UObject*>(nullptr, nullptr,
                                                                   STR("/Script/UMG.Default__WidgetLayoutLibrary"));
            auto* sbl = UObjectGlobals::StaticFindObject<UObject*>(nullptr, nullptr,
                                                                   STR("/Script/UMG.Default__SlateBlueprintLibrary"));
            if (m_mouse_ok < 0)
            {
                m_mouse_ok = verify_params(m_layer_canvas, L"GetCachedGeometry", {{L"ReturnValue", 0x00}}) &&
                                     verify_params(wll, L"GetMousePositionOnPlatform", {{L"ReturnValue", 0x00}}) &&
                                     verify_params(sbl, L"AbsoluteToLocal",
                                                   {{L"Geometry", 0x00},
                                                    {L"AbsoluteCoordinate", 0x40},
                                                    {L"ReturnValue", 0x50}})
                                 ? 1
                                 : 0;
                Output::send<LogLevel::Default>(STR("[Lodestone] focus: map mouse {}\n"),
                                                m_mouse_ok ? STR("ready") : STR("UNAVAILABLE (layout mismatch)"));
            }
            ParamsGeometry geo{};
            ParamsMouse mouse{};
            if (m_mouse_ok != 1 || !Engine::call_sized(m_layer_canvas, L"GetCachedGeometry", geo) ||
                !Engine::call_sized(wll, L"GetMousePositionOnPlatform", mouse))
            {
                return false;
            }
            ParamsAbsoluteToLocal local{};
            std::memcpy(local.Geometry, geo.ReturnValue, sizeof(local.Geometry));
            local.AbsoluteCoordinate = mouse.ReturnValue;
            if (!Engine::call_sized(sbl, L"AbsoluteToLocal", local))
            {
                return false;
            }
            x = local.ReturnValue.X;
            y = local.ReturnValue.Y;
            return x == x && y == y;
        }

        auto focus_from_map() -> void
        {
            if (m_menu_open || m_collapsed || !m_calibration || !m_layer_canvas ||
                !slot_live(m_layer_canvas, m_layer_canvas_idx))
            {
                return;
            }
            double mx = 0, my = 0;
            if (!map_mouse(mx, my))
            {
                focus_say(L"Cannot read the mouse on the map. Close it, look at a marker and press F3");
                return;
            }
            const double scale = dot_render_scale(m_applied_zoom);
            const size_t pooled = std::min(m_emit_cursor, m_dots.size());
            std::vector<Focus::Choice> choices(pooled, Focus::Choice{0.0, -1.0, 0.0});
            double closest = 1.0e18;
            for (size_t i = 0; i < pooled; ++i)
            {
                const Dot& d = m_dots[i];
                if (d.base_hidden || d.backing || !is_layer_on(d.layer_id))
                {
                    continue;
                }
                const auto pos = project(d.wx, d.wy);   // NaN on the other map: never picked
                choices[i].off = std::hypot(pos.x - mx, pos.y - my);
                choices[i].limit = d.base_size * scale * 0.75;   // the icon and a little around it
                closest = std::min(closest, choices[i].off == choices[i].off ? choices[i].off : closest);
            }
            const int pick = Focus::pick(choices);
            Output::send<LogLevel::Default>(
                STR("[Lodestone] focus: map mouse at ({:.0f},{:.0f}), closest icon {:.1f} away, icon scale {:.3f}, {}\n"),
                mx, my, closest, scale, pick < 0 ? STR("none under it") : STR("picked one"));
            if (pick < 0)
            {
                if (m_focus.on)
                {
                    focus_end(L"Focus off");
                }
                return;
            }
            const Dot& d = m_dots[static_cast<size_t>(pick)];
            if (m_focus.on && m_focus.layer == d.layer_id &&
                std::hypot(m_focus.x - d.wx, m_focus.y - d.wy) < (m_focus.moves ? 500.0 : 2.0))
            {
                focus_end(L"Focus off");
                return;
            }
            FocusTarget t;
            t.layer = d.layer_id;
            t.x = d.wx;
            t.y = d.wy;
            t.icon = d.icon;
            t.color = d.color;
            focus_start(std::move(t));
        }

        // F4: the player is standing at the way in to the focused target.
        auto save_way_in_here() -> void
        {
            double px = 0, py = 0, pz = 0, yaw = 0;
            bool has_yaw = false;
            if (m_focus.moves)
            {
                focus_say(L"A way in only works for something that stays put");
                return;
            }
            if (!player_pose(px, py, pz, yaw, has_yaw))
            {
                return;
            }
            const bool kept = Focus::save_way_in(m_ways_in, {m_focus.x, m_focus.y, px, py, pz});
            m_focus.passed = kept;   // we are standing at it
            m_next_compass_recompute = {};
            bool written = false;
            if (const auto path = ways_in_path(); !path.empty())
            {
                std::wofstream f(path.c_str(), std::ios::trunc);
                if (f)
                {
                    Focus::write_ways_in(f, m_ways_in);
                    f.flush();
                    written = f.good();
                }
            }
            Output::send<LogLevel::Default>(
                STR("[Lodestone] focus: way in {} for target ({:.0f},{:.0f}): ({:.0f},{:.0f},{:.0f}) = map ({}, {})\n"),
                kept ? STR("saved") : STR("removed"), m_focus.x, m_focus.y, px, py, pz,
                std::llround((py - 158000.0) / 459.0), std::llround((px + 123888.0) / 459.0));
            focus_say(!written ? L"Could not write ways_in.txt: kept until you quit"
                      : kept   ? L"Way in saved here (F4 here again removes it)"
                               : L"Way in removed");
        }

        // The text under the compass: what, how far, which way, and any hint.
        auto tick_focus_label(bool active, double px, double py, double pz, double yaw, bool has_yaw) -> void
        {
            if (!m_focus_label || !m_focus_label_slot)
            {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (active && now < m_next_focus_text)
            {
                return;
            }
            m_next_focus_text = now + std::chrono::milliseconds(250);
            std::wstring text;
            if (active && m_focus.on)
            {
                const FocusAim aim = focus_aim();
                const double dx = aim.x - px, dy = aim.y - py;
                text = m_focus.name;
                if (m_focus.moves && !m_focus.obj)
                {
                    text += L" (last seen)";
                }
                text += aim.way_in ? L"\nWay in: " : L"\n";
                text += Focus::guide_text(std::hypot(dx, dy), aim.z - pz, aim.has_z, has_yaw,
                                          OffScreen::turn(dx, dy, yaw));
                const wchar_t* tip = focus_way_in() ? nullptr : Focus::tip_for(m_focus.x, m_focus.y);
                if (tip && !m_focus.moves)
                {
                    text += L"\n";
                    text += tip;
                }
                if (!m_focus.hunt.empty())
                {
                    text += L"\nWithin 300 m: " + hunt_text(m_focus.hunt, L", ", 6);
                }
            }
            if (active && now < m_focus_msg_until)
            {
                text += text.empty() ? L"" : L"\n";
                text += m_focus_msg;
            }
            if (!text.empty() && text != m_focus_text)
            {
                Engine::ParamsSetText st{FText(text.c_str())};
                Engine::call(m_focus_label, L"SetText", st);
                m_focus_text = text;
            }
            if (text.empty() == m_focus_label_shown)
            {
                m_focus_label_shown = !text.empty();
                Engine::ParamsSetVisibility v{m_focus_label_shown ? Engine::Vis_HitTestInvisible
                                                                  : Engine::Vis_Collapsed};
                Engine::call(m_focus_label, L"SetVisibility", v);
            }
        }

        // The big map keeps every icon (that is where the next target is picked), so ring
        // the focused one. Map open only, after the overlay canvas is known to be alive.
        auto tick_focus_ring() -> void
        {
            if (m_focus_ring && (m_focus_ring_parent != m_layer_canvas || !slot_live(m_focus_ring, m_focus_ring_idx)))
            {
                m_focus_ring = m_focus_ring_slot = nullptr;   // went with the old map
                m_focus_ring_shown = false;
            }
            const double nan = std::nan("");
            const auto pos = m_focus.on && m_calibration ? project(m_focus.x, m_focus.y) : Project::Vec2{nan, nan};
            const bool want = pos.x == pos.x && pos.y == pos.y;
            if (want && !m_focus_ring)
            {
                auto* image_class =
                    UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
                if (!image_class)
                {
                    return;
                }
                FStaticConstructObjectParameters params{image_class, m_layer_canvas};
                UObject* ring = UObjectGlobals::StaticConstructObject(params);
                Engine::ParamsAddChildToCanvas add{ring, nullptr};
                if (!ring || !Engine::call(m_layer_canvas, L"AddChildToCanvas", add) || !add.ReturnValue)
                {
                    return;
                }
                m_focus_ring = ring;
                m_focus_ring_idx = ring->GetInternalIndex();
                m_focus_ring_slot = add.ReturnValue;
                m_focus_ring_parent = m_layer_canvas;
                m_focus_ring_shown = true;   // a new widget is visible
                constexpr double px = 56.0;
                Style::make_round(ring, px / 2.0, 5.0, 1.0f, 0.82f, 0.15f, 1.0f);
                Engine::ParamsSetColorAndOpacity c{{1.0f, 0.82f, 0.15f, 0.30f}};
                Engine::call(ring, L"SetColorAndOpacity", c);
                Engine::ParamsSetAutoSize aut{false};
                Engine::call(m_focus_ring_slot, L"SetAutoSize", aut);
                Engine::ParamsSetAlignment al{{0.5, 0.5}};
                Engine::call(m_focus_ring_slot, L"SetAlignment", al);
                Engine::ParamsSetSize size{{px, px}};
                Engine::call(m_focus_ring_slot, L"SetSize", size);
            }
            if (!m_focus_ring)
            {
                return;
            }
            if (want)
            {
                Engine::ParamsSetPosition at{{pos.x, pos.y}};
                Engine::call(m_focus_ring_slot, L"SetPosition", at);
                const double scale = dot_render_scale(m_applied_zoom);
                Engine::ParamsSetRenderScale rs{{scale, scale}};
                Engine::call(m_focus_ring, L"SetRenderScale", rs);
            }
            if (want != m_focus_ring_shown)
            {
                Engine::ParamsSetVisibility v{want ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                Engine::call(m_focus_ring, L"SetVisibility", v);
                m_focus_ring_shown = want;
            }
        }

        auto drop_world_marks() -> void
        {
            m_focus_label = m_focus_label_slot = nullptr;
            m_focus_text.clear();
            m_focus_label_shown = false;
            m_wm_canvas = nullptr;
            m_wm_canvas_idx = -1;
            for (auto& m : m_wm)
            {
                m = WorldMark{};
            }
        }

        auto build_world_marks() -> void
        {
            if (m_wm_canvas && !slot_live(m_wm_canvas, m_wm_canvas_idx))
            {
                drop_world_marks();
            }
            const auto now = std::chrono::steady_clock::now();
            if (!g_world_marker || (m_wm_canvas && now < m_next_wm_scan))
            {
                return;
            }
            m_next_wm_scan = now + std::chrono::milliseconds(5000);
            UObject* root = hud_root();
            if (!root)
            {
                return;
            }
            const std::wstring root_name = root->GetFullName();
            if (m_wm_canvas)
            {
                if (m_wm_root_name == root_name)
                {
                    return;
                }
                drop_world_marks();   // HUD rebuilt
            }
            auto* canvas_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
            auto* image_class = UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            auto* txt_class = UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.TextBlock"));
            if (!canvas_class || !image_class || !txt_class)
            {
                return;
            }
            sweep_stale_hud_canvas(root, L"Lodestone_WorldMarks");
            {
                FStaticConstructObjectParameters params{canvas_class, root};
                params.Name = FName(STR("Lodestone_WorldMarks"));
                m_wm_canvas = UObjectGlobals::StaticConstructObject(params);
            }
            if (!m_wm_canvas)
            {
                return;
            }
            Engine::ParamsAddChildToCanvas add{m_wm_canvas, nullptr};
            if (!Engine::call(root, L"AddChildToCanvas", add) || !add.ReturnValue)
            {
                m_wm_canvas = nullptr;
                return;
            }
            m_wm_canvas_idx = m_wm_canvas->GetInternalIndex();
            {
                UObject* slot = add.ReturnValue;
                Engine::ParamsSetAnchors fa{0, 0, 1, 1};   // stretch over the whole viewport
                Engine::call(slot, L"SetAnchors", fa);
                Engine::ParamsSetOffsets fo{0.0f, 0.0f, 0.0f, 0.0f};
                Engine::call(slot, L"SetOffsets", fo);
                Engine::ParamsSetZOrder z{40};
                Engine::call(slot, L"SetZOrder", z);
                Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                Engine::call(m_wm_canvas, L"SetVisibility", v);
            }
            auto add_child = [&](UObject* w, double ax, double ay) -> UObject* {
                Engine::ParamsAddChildToCanvas a{w, nullptr};
                if (!Engine::call(m_wm_canvas, L"AddChildToCanvas", a) || !a.ReturnValue)
                {
                    return nullptr;
                }
                Engine::ParamsSetAnchors an{0, 0, 0, 0};
                Engine::call(a.ReturnValue, L"SetAnchors", an);
                Engine::ParamsSetAlignment al{{ax, ay}};
                Engine::call(a.ReturnValue, L"SetAlignment", al);
                return a.ReturnValue;
            };
            for (auto& m : m_wm)
            {
                if (&m == &m_wm[0])
                {
                    FStaticConstructObjectParameters hp{image_class, m_wm_canvas};
                    m.halo = UObjectGlobals::StaticConstructObject(hp);
                    m.halo_slot = m.halo ? add_child(m.halo, 0.5, 0.5) : nullptr;
                    if (m.halo_slot)
                    {
                        Style::make_round(m.halo, kHaloPx / 2.0);
                    }
                }
                FStaticConstructObjectParameters ip{image_class, m_wm_canvas};
                m.icon = UObjectGlobals::StaticConstructObject(ip);
                m.icon_slot = m.icon ? add_child(m.icon, 0.5, 1.0) : nullptr;   // bottom tip on the spot
                FStaticConstructObjectParameters tp{txt_class, m_wm_canvas};
                m.label = UObjectGlobals::StaticConstructObject(tp);
                m.label_slot = m.label ? add_child(m.label, 0.5, 0.0) : nullptr;
                if (m.label_slot)
                {
                    Engine::ParamsSetTextColor tc{{1.0f, 1.0f, 1.0f, 0.95f}, 0};
                    Engine::call(m.label, L"SetColorAndOpacity", tc);
                    Engine::ParamsSetJustification j{1};   // centre
                    Engine::call(m.label, L"SetJustification", j);
                    Engine::ParamsSetRenderScale rs{{0.6, 0.6}};
                    Engine::call(m.label, L"SetRenderScale", rs);
                }
                FStaticConstructObjectParameters ap{image_class, m_wm_canvas};
                m.arrow = UObjectGlobals::StaticConstructObject(ap);
                m.arrow_slot = m.arrow ? add_child(m.arrow, 0.5, 0.5) : nullptr;
                for (UObject* w : {m.icon, m.label, m.arrow, m.halo})
                {
                    if (w)
                    {
                        Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                        Engine::call(w, L"SetVisibility", v);
                    }
                }
            }
            {
                FStaticConstructObjectParameters fp{txt_class, m_wm_canvas};
                m_focus_label = UObjectGlobals::StaticConstructObject(fp);
                m_focus_label_slot = m_focus_label ? add_child(m_focus_label, 0.5, 0.0) : nullptr;
                if (m_focus_label_slot)
                {
                    // Top centre, below the compass and its "behind you" row when it is there.
                    Engine::ParamsSetAnchors an{0.5, 0.0, 0.5, 0.0};
                    Engine::call(m_focus_label_slot, L"SetAnchors", an);
                    const double top = g_compass && g_compass_ay < 0.25 ? g_compass_oy + g_compass_h + 62.0 : 60.0;
                    Engine::ParamsSetOffsets lo{0.0f, static_cast<float>(top), 1400.0f, 160.0f};
                    Engine::call(m_focus_label_slot, L"SetOffsets", lo);
                    Engine::ParamsSetTextColor tc{{1.0f, 0.88f, 0.45f, 1.0f}, 0};
                    Engine::call(m_focus_label, L"SetColorAndOpacity", tc);
                    Engine::ParamsSetJustification j{1};   // centre
                    Engine::call(m_focus_label, L"SetJustification", j);
                    Engine::ParamsSetRenderScale rs{{0.7, 0.7}};
                    Engine::call(m_focus_label, L"SetRenderScale", rs);
                    Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                    Engine::call(m_focus_label, L"SetVisibility", v);
                }
            }
            m_wm_root_name = root_name;
            Output::send<LogLevel::Default>(STR("[Lodestone] world marker built on {}\n"), root_name);
        }

        auto hide_world_mark(WorldMark& m) -> void
        {
            if (!m.shown)
            {
                return;
            }
            for (UObject* w : {m.icon, m.label, m.arrow, m.halo})
            {
                if (w)
                {
                    Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                    Engine::call(w, L"SetVisibility", v);
                }
            }
            m.shown = false;
            m.label_shown = false;
            m.arrow_shown = false;
            m.halo_shown = false;
        }

        static auto world_item_name(int id) -> std::wstring
        {
            if (id >= 0 && static_cast<size_t>(id) < std::size(Data::kLayers))
            {
                return Data::kLayers[id].display;
            }
            switch (id)
            {
            case kEffigyLayer: return L"Effigy";
            case kNoteLayer: return L"Note";
            case kEggLayer: return L"Egg";
            case kFastTravelLayer: return L"Fast Travel";
            case kTowerLayer: return L"Syndicate Tower";
            case kSealedLayer: return L"Sealed Realm";
            case kDungeonLayer: return L"Dungeon";
            case kBossDungeonLayer: return L"Boss Dungeon";
            case kSchematicLayer: return L"Schematic";
            case kLuckyLayer: return L"Lucky Pal";
            case kCatchLayer: return L"Pal to catch";
            case kHuntLayer: return L"Hunting ground";
            default: return layer_key(id);
            }
        }

        // Rebuild m_world_items (4 times a second): everything on a layer that is on and
        // close enough. Needs no map open, except fast travel / towers / sealed realms,
        // which are only known from the map's own points. Returns true when rebuilt.
        auto refresh_world_items(double px, double py, double pz) -> bool
        {
            const auto now = std::chrono::steady_clock::now();
            if (now < m_next_world_items)
            {
                return false;
            }
            m_next_world_items = now + std::chrono::milliseconds(250);
            const double item_r = g_world_item_range * 100.0;
            const double find_r = g_world_marker_range * 100.0;   // effigies + notes
            std::vector<WorldItems::Item> items;
            auto add = [&](int layer, uint64_t key, double x, double y, double z, bool has_z, const wchar_t* icon,
                           const Engine::FLinearColor_& c, double range) {
                WorldItems::Item it{layer, key, x, y, z, has_z, icon, c.R, c.G, c.B, c.A};
                it.dist = WorldItems::distance(it, px, py, pz);
                if (it.dist <= range)
                {
                    items.push_back(it);
                }
            };
            auto near_xy = [&](double x, double y, double range) {
                return std::abs(x - px) <= range && std::abs(y - py) <= range;
            };
            // Same spot on two layers = two items. Never 0, which means a free slot.
            auto spot_key = [](int layer, double x, double y) {
                return (track_key(x, y) * 0x9E3779B97F4A7C15ull + static_cast<uint64_t>(layer) + 1) | 1ull;
            };

            static_assert(std::size(Data::kLayerZ) == std::size(Data::kLayers));
            static_assert(std::size(Data::kNoteZ) == std::size(Data::kNotes));
            for (size_t l = 0; item_r > 0.0 && l < std::size(Data::kLayers); ++l)
            {
                const auto& layer = Data::kLayers[l];
                const int id = static_cast<int>(l);
                if (!is_layer_on(id) || Data::kLayerZ[l].count != layer.count)
                {
                    continue;
                }
                const Engine::FLinearColor_ color{Style::srgb8(layer.r), Style::srgb8(layer.g),
                                                  Style::srgb8(layer.b), 1.0f};
                for (size_t i = 0; i < layer.count; ++i)
                {
                    const double x = layer.points[i].x, y = layer.points[i].y;
                    if (near_xy(x, y, item_r) && !chest_gone(id, i))
                    {
                        const int32_t z = Data::kLayerZ[l].z[i];
                        add(id, spot_key(id, x, y), x, y, z, z != INT32_MIN, layer.icon, color, item_r);
                    }
                }
            }
            // Effigies + notes not collected yet. Unknown = none: a marker on one already
            // taken sends you looking for something that is not there.
            if (m_collected_known && is_layer_on(kEffigyLayer))
            {
                for (size_t i = 0; i < std::size(Data::kEffigies); ++i)
                {
                    const auto& e = Data::kEffigies[i];
                    const int type = i < Data::kEffigyTypeCount ? Data::kEffigyType[i] : 0;
                    if (!near_xy(e.x, e.y, find_r) ||
                        (g_track_relic >= 0 && (i >= Data::kEffigyTypeCount || type != g_track_relic)) ||
                        m_collected.contains(Collected::guid_key(e.guid)))
                    {
                        continue;
                    }
                    const wchar_t* icon =
                        (type >= 0 && type < Data::kRelicTypeCount) ? Data::kRelicTypeIcon[type] : Data::kEffigyIcon;
                    const int32_t z = Data::kEffigyZ[i];
                    add(kEffigyLayer, spot_key(kEffigyLayer, e.x, e.y), e.x, e.y, z, z != INT32_MIN, icon,
                        {0.35f, 1.0f, 0.20f, 1.0f}, find_r);
                }
            }
            if (m_collected_known && is_layer_on(kNoteLayer))
            {
                for (size_t i = 0; i < std::size(Data::kNotes); ++i)
                {
                    const auto& n = Data::kNotes[i];
                    if (!near_xy(n.x, n.y, find_r) || m_collected.contains(Collected::fold(n.row)))
                    {
                        continue;
                    }
                    const int32_t z = Data::kNoteZ[i];
                    add(kNoteLayer, spot_key(kNoteLayer, n.x, n.y), n.x, n.y, z, z != INT32_MIN, Data::kNoteIcon,
                        {1.0f, 1.0f, 1.0f, 1.0f}, find_r);
                }
            }
            if (item_r > 0.0)
            {
                // Fast travel / towers / sealed realms: from the last map open.
                const size_t pooled = std::min(m_emit_cursor, m_dots.size());
                for (size_t i = 0; i < pooled; ++i)
                {
                    const Dot& d = m_dots[i];
                    if ((d.layer_id != kFastTravelLayer && d.layer_id != kTowerLayer && d.layer_id != kSealedLayer) ||
                        d.base_hidden || !is_layer_on(d.layer_id) || !near_xy(d.wx, d.wy, item_r))
                    {
                        continue;
                    }
                    const auto z = m_poi_z.find(track_key(d.wx, d.wy));
                    const bool has_z = z != m_poi_z.end();
                    add(d.layer_id, spot_key(d.layer_id, d.wx, d.wy), d.wx, d.wy, has_z ? z->second : 0.0, has_z,
                        d.icon, d.color, item_r);
                }
                struct LiveLayer
                {
                    int layer;
                    const wchar_t* icon;
                    Engine::FLinearColor_ color;
                };
                static const LiveLayer kLive[] = {
                    {kEggLayer, Data::kEggIcon, {1.0f, 0.82f, 0.15f, 1.0f}},
                    {kDungeonLayer, kDungeonIcon, kDungeonColor},
                    {kBossDungeonLayer, kBossDungeonIcon, kBossDungeonColor},
                    {kSchematicLayer, kSchematicIcon, kSchematicColor},
                    {kLuckyLayer, kLuckyIcon, kLuckyColor},
                    {kCatchLayer, kCatchIcon, kCatchColor},
                };
                for (const auto& ll : kLive)
                {
                    const auto found = m_live_items.find(ll.layer);
                    if (found == m_live_items.end() || !is_layer_on(ll.layer))
                    {
                        continue;
                    }
                    for (const auto& c : found->second)
                    {
                        double x = 0, y = 0, z = 0;
                        if (!slot_live(c.obj, c.idx) || !Engine::actor_location(c.obj, x, y, z) ||
                            (x == 0.0 && y == 0.0))
                        {
                            continue;
                        }
                        // By actor, not position: a Pal walks.
                        const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(c.obj)) * 31 +
                                              static_cast<uint64_t>(ll.layer)) | 1ull;
                        add(ll.layer, key, x, y, z, true, ll.icon, ll.color, item_r);
                    }
                }
            }
            const size_t in_range = items.size();
            m_world_items = WorldItems::pick(std::move(items), static_cast<size_t>(g_world_item_max),
                                             static_cast<size_t>(kWorldItemPerLayer));
            if (in_range > 0 && now >= m_next_world_items_log)
            {
                m_next_world_items_log = now + std::chrono::seconds(60);
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] world items: {} in range, {} shown ({} markers out of view with an arrow), nearest {} "
                        "{:.0f}m (took {}us)\n"),
                    in_range, m_world_items.size(), m_wm_arrows, layer_key(m_world_items.front().layer),
                    m_world_items.front().dist / 100.0,
                    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - now)
                        .count());
            }
            return true;
        }

        // One marker to show this frame, and where place_world_marks put it.
        struct MarkReq
        {
            WorldMark* m;
            const wchar_t* icon;
            Engine::FLinearColor_ color;
            double wx, wy, wz;     // no known height = the player's: right direction, no up/down
            std::wstring name;     // empty = no label while it is in view
            bool first;            // the tracked Pal, the focus: never the one without an arrow
            int kind = -1;         // the tracked Pal's TrackKind (see kind_color)
            double dist = 0.0;
            bool show = false;
            bool off = false;      // out of view: on the ring, with an arrow
            double x = 0.0, y = 0.0;
            double angle = 0.0;    // where the arrow points (see OffScreen)
        };

        // On its spot when that is in view, else on the ring (nearest WorldArrowMax).
        auto place_world_marks(std::vector<MarkReq>& reqs, UObject* pc, double px, double py, double pz,
                               double yaw, bool has_yaw) -> void
        {
            const bool know_screen = m_vp_w > 1.0 && m_vp_h > 1.0;
            std::vector<size_t> off;
            for (size_t i = 0; i < reqs.size(); ++i)
            {
                MarkReq& r = reqs[i];
                const double dx = r.wx - px, dy = r.wy - py, dz = r.wz - pz;
                r.dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                // Aim a little above the point: spawn points sit on the ground, effigies at their base.
                ParamsProjectToWidget pp{pc, {r.wx, r.wy, r.wz + 120.0}, {}, false, false};
                const bool ahead = Engine::call(m_wll, L"ProjectWorldLocationToWidgetPosition", pp) && pp.ReturnValue;
                r.x = pp.ScreenPosition.X;
                r.y = pp.ScreenPosition.Y;
                if (ahead && (!know_screen || OffScreen::in_view(r.x, r.y, m_vp_w, m_vp_h)))
                {
                    r.show = true;
                    continue;
                }
                if (know_screen && (ahead || has_yaw))
                {
                    r.angle = ahead ? OffScreen::toward(r.x, r.y, m_vp_w, m_vp_h) : OffScreen::turn(dx, dy, yaw);
                    off.push_back(i);
                }
            }
            std::stable_sort(off.begin(), off.end(), [&](size_t a, size_t b) {
                return reqs[a].first != reqs[b].first ? reqs[a].first : reqs[a].dist < reqs[b].dist;
            });
            // The focused target, and a real tracked Pal next to it, always get their arrow.
            off.resize(std::min(off.size(), static_cast<size_t>(std::max(g_world_arrow_max, m_focus.on ? 2 : 0))));
            // Slot order, not distance, so two in the same direction do not trade places.
            std::sort(off.begin(), off.end());
            std::vector<double> angles;
            for (size_t i : off)
            {
                angles.push_back(reqs[i].angle);
            }
            angles = OffScreen::spread(angles, OffScreen::kSeparation);
            for (size_t k = 0; k < off.size(); ++k)
            {
                MarkReq& r = reqs[off[k]];
                const auto at = OffScreen::ring(angles[k], m_vp_w, m_vp_h);
                r.x = at.x;
                r.y = at.y;
                r.show = r.off = true;
            }
            m_wm_arrows = off.size();
        }

        auto draw_world_mark(const MarkReq& r, double pz) -> void
        {
            WorldMark& m = *r.m;
            if (!m.icon_slot || !r.show)
            {
                hide_world_mark(m);
                return;
            }
            const double isz = r.kind == TrackLive         ? 48.0
                               : r.kind == TrackRemembered ? 40.0
                               : r.kind == TrackSpawn      ? 28.0
                                                           : 34.0;
            const wchar_t* const icon = r.icon;
            const Engine::FLinearColor_ color = r.color;
            const auto now = std::chrono::steady_clock::now();
            const bool resized = m.size != isz;
            m.size = isz;
            const bool same = !resized && m.drawn && m.cur_icon == icon && m.cur_color.R == color.R &&
                              m.cur_color.G == color.G && m.cur_color.B == color.B;
            if (!same || (icon && !m.styled && now >= m.next_style))
            {
                const bool glyph = icon && Style::icon_is_glyph(icon) && !Style::icon_is_framed(icon);
                UObject* tex =
                    (icon && m_icons_ready.load(std::memory_order_acquire)) ? layer_texture(icon) : nullptr;
                if (tex)
                {
                    Engine::ParamsSetBrushFromTexture b{tex, false};
                    Engine::call(m.icon, L"SetBrushFromTexture", b);
                    Style::make_image(m.icon, isz);
                    Engine::ParamsSetColorAndOpacity c{glyph ? color : Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}};
                    Engine::call(m.icon, L"SetColorAndOpacity", c);
                }
                else
                {
                    Engine::ParamsSetBrushResourceObject none{nullptr};
                    Engine::call(m.icon, L"SetBrushResourceObject", none);
                    Style::make_round(m.icon, isz / 2.0);
                    Engine::ParamsSetColorAndOpacity c{color};
                    Engine::call(m.icon, L"SetColorAndOpacity", c);
                }
                m.cur_icon = icon;
                m.cur_color = color;
                m.drawn = true;
                m.styled = tex != nullptr;
                m.next_style = now + std::chrono::seconds(1);   // texture not loaded yet: try again
            }
            // The slot's point is the icon's bottom edge: on the ring, centre it instead.
            const float sx = static_cast<float>(r.x);
            const float sy = static_cast<float>(r.off ? r.y + isz / 2.0 : r.y);
            const bool moved = !m.shown || resized || std::abs(sx - m.sx) >= 0.5f || std::abs(sy - m.sy) >= 0.5f ||
                               r.off != m.off;
            if (moved)
            {
                Engine::ParamsSetOffsets io{sx, sy, static_cast<float>(isz), static_cast<float>(isz)};
                Engine::call(m.icon_slot, L"SetOffsets", io);
            }
            if (m.cur_kind != r.kind)
            {
                m.cur_kind = r.kind;
                Engine::ParamsSetRenderOpacity ro{r.kind == TrackSpawn ? 0.6f : 1.0f};   // only a maybe
                Engine::call(m.icon, L"SetRenderOpacity", ro);
                if (m.label)
                {
                    Engine::ParamsSetTextColor tc{kind_color(r.kind, {1.0f, 1.0f, 1.0f, 0.95f}), 0};
                    Engine::call(m.label, L"SetColorAndOpacity", tc);
                }
                if (m.arrow && m.arrow_styled)
                {
                    Engine::ParamsSetColorAndOpacity ac{kind_color(r.kind, kArrowColor)};
                    Engine::call(m.arrow, L"SetColorAndOpacity", ac);
                }
                if (m.halo)
                {
                    Engine::ParamsSetColorAndOpacity hc{kind_color(r.kind, kArrowColor)};
                    Engine::call(m.halo, L"SetColorAndOpacity", hc);
                    // A steady glow for "last seen"; a real one's pulse overwrites both below.
                    Engine::ParamsSetRenderOpacity ho{0.35f};
                    Engine::call(m.halo, L"SetRenderOpacity", ho);
                    Engine::ParamsSetRenderScale hs{{0.8, 0.8}};
                    Engine::call(m.halo, L"SetRenderScale", hs);
                }
            }
            const bool want_halo = m.halo_slot && (r.kind == TrackLive || r.kind == TrackRemembered);
            if (want_halo)
            {
                if (moved || !m.halo_shown)
                {
                    Engine::ParamsSetOffsets ho{sx, sy - static_cast<float>(isz / 2.0), static_cast<float>(kHaloPx),
                                                static_cast<float>(kHaloPx)};
                    Engine::call(m.halo_slot, L"SetOffsets", ho);
                }
                if (r.kind == TrackLive)
                {
                    const double p = pulse(now);
                    Engine::ParamsSetRenderOpacity ho{static_cast<float>(0.2 + 0.55 * p)};
                    Engine::call(m.halo, L"SetRenderOpacity", ho);
                    Engine::ParamsSetRenderScale hs{{0.8 + 0.2 * p, 0.8 + 0.2 * p}};
                    Engine::call(m.halo, L"SetRenderScale", hs);
                }
            }
            if (m.halo && want_halo != m.halo_shown)
            {
                Engine::ParamsSetVisibility v{want_halo ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                Engine::call(m.halo, L"SetVisibility", v);
                m.halo_shown = want_halo;
            }
            // In view: name + distance for the nearest of its layer. On the ring: always the
            // distance, and the name only for the tracked Pal.
            const bool want_label = m.label_slot && (r.off || !r.name.empty());
            if (want_label)
            {
                const double dz = r.wz - pz;
                std::wstring text;
                if (!r.name.empty() && (!r.off || r.first))
                {
                    text = r.name + L"  ";
                }
                wchar_t buf[32];
                std::swprintf(buf, std::size(buf), L"%.0fm", r.dist / 100.0);
                text += buf;
                if (std::abs(dz) >= 800.0)
                {
                    std::swprintf(buf, std::size(buf), dz > 0 ? L"  (%.0fm up)" : L"  (%.0fm down)",
                                  std::abs(dz) / 100.0);
                    text += buf;
                }
                if (text != m.cur_text)
                {
                    Engine::ParamsSetText st{FText(text.c_str())};
                    Engine::call(m.label, L"SetText", st);
                    m.cur_text = text;
                }
                if (moved || !m.label_shown)
                {
                    // Under the icon, or over it when the arrow points down.
                    const bool over = r.off && std::cos(r.angle * OffScreen::kPi / 180.0) < -0.2;
                    Engine::ParamsSetOffsets lo{sx, over ? sy - static_cast<float>(isz) - 28.0f : sy + 2.0f, 320.0f,
                                                30.0f};
                    Engine::call(m.label_slot, L"SetOffsets", lo);
                }
            }
            bool want_arrow = r.off && m.arrow_slot;
            if (want_arrow && !m.arrow_styled)
            {
                UObject* tex =
                    m_icons_ready.load(std::memory_order_acquire) ? layer_texture(L"T_icon_map_player") : nullptr;
                if (tex)
                {
                    Engine::ParamsSetBrushFromTexture b{tex, false};
                    Engine::call(m.arrow, L"SetBrushFromTexture", b);
                    Style::make_image(m.arrow, kArrowPx);
                    Engine::ParamsSetColorAndOpacity c{kind_color(r.kind, kArrowColor)};
                    Engine::call(m.arrow, L"SetColorAndOpacity", c);
                    m.arrow_styled = true;
                }
                want_arrow = m.arrow_styled;   // an unstyled image is a white square
            }
            // Rotating a widget makes Slate redraw: only on a change you can see.
            const bool turned = std::abs(r.angle - m.angle) >= 1.0;
            if (want_arrow && (moved || turned || !m.arrow_shown))
            {
                const double a = r.angle * OffScreen::kPi / 180.0, out = isz / 2.0 + kArrowPx / 2.0 + 3.0;
                Engine::ParamsSetOffsets ao{static_cast<float>(r.x + out * std::sin(a)),
                                            static_cast<float>(r.y - out * std::cos(a)),
                                            static_cast<float>(kArrowPx), static_cast<float>(kArrowPx)};
                Engine::call(m.arrow_slot, L"SetOffsets", ao);
                Engine::ParamsSetRenderTransformAngle ra{static_cast<float>(r.angle)};
                Engine::call(m.arrow, L"SetRenderTransformAngle", ra);
                m.angle = r.angle;
            }
            if (m.arrow && want_arrow != m.arrow_shown)
            {
                Engine::ParamsSetVisibility v{want_arrow ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                Engine::call(m.arrow, L"SetVisibility", v);
                m.arrow_shown = want_arrow;
            }
            if (moved)
            {
                m.sx = sx;
                m.sy = sy;
                m.off = r.off;
            }
            if (!m.shown)
            {
                Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                Engine::call(m.icon, L"SetVisibility", v);
                m.shown = true;
            }
            if (m.label && want_label != m.label_shown)
            {
                Engine::ParamsSetVisibility v{want_label ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                Engine::call(m.label, L"SetVisibility", v);
                m.label_shown = want_label;
            }
        }

        // Screen size in widget units (m_vp_w / m_vp_h), re-read every 2 s.
        auto refresh_viewport(std::chrono::steady_clock::time_point now) -> void
        {
            if (now < m_next_vp_check)
            {
                return;
            }
            m_next_vp_check = now + std::chrono::seconds(2);
            auto* wll =
                UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/UMG.Default__WidgetLayoutLibrary"));
            UObject* ctx = live_mm_pc();
            struct
            {
                UObject* WorldContextObject{};
                Engine::FVector2D_ ReturnValue{};
            } vs{ctx, {}};
            struct
            {
                UObject* WorldContextObject{};
                float ReturnValue{};
            } sc{ctx, 0.0f};
            if (wll && ctx && Engine::call_sized(wll, L"GetViewportSize", vs) &&
                Engine::call_sized(wll, L"GetViewportScale", sc) && sc.ReturnValue > 0.01f &&
                vs.ReturnValue.X > 1.0 && vs.ReturnValue.Y > 1.0)
            {
                m_vp_w = vs.ReturnValue.X / sc.ReturnValue;
                m_vp_h = vs.ReturnValue.Y / sc.ReturnValue;
            }
        }

        auto tick_world_marks() -> void
        {
            if (!m_wm_canvas || !slot_live(m_wm_canvas, m_wm_canvas_idx))
            {
                return;
            }
            UObject* const pc = live_mm_pc();
            double px = 0, py = 0, pz = 0, yaw = 0;
            bool has_yaw = false;
            const bool active = g_world_marker && !m_map_shown && pc && player_pose(px, py, pz, yaw, has_yaw);
            if (active && m_wll_ok < 0)
            {
                m_wll = UObjectGlobals::StaticFindObject<UObject*>(nullptr, nullptr,
                                                                   STR("/Script/UMG.Default__WidgetLayoutLibrary"));
                m_wll_ok = verify_params(m_wll, L"ProjectWorldLocationToWidgetPosition",
                                         {{L"PlayerController", 0x00},
                                          {L"WorldLocation", 0x08},
                                          {L"ScreenPosition", 0x20},
                                          {L"bPlayerViewportRelative", 0x30},
                                          {L"ReturnValue", 0x31}})
                               ? 1
                               : 0;
                Output::send<LogLevel::Default>(STR("[Lodestone] world marker projection {}\n"),
                                                m_wll_ok ? STR("ready") : STR("UNAVAILABLE (layout mismatch)"));
            }
            tick_focus_label(active, px, py, pz, yaw, has_yaw);
            if (!active || m_wll_ok != 1)
            {
                for (auto& m : m_wm)
                {
                    hide_world_mark(m);
                }
                return;
            }
            refresh_viewport(std::chrono::steady_clock::now());
            std::vector<MarkReq> reqs;
            // Slot 0: the tracked Pal.
            {
                const Nearest* n = nullptr;
                if (is_layer_on(kPalSpeciesLayer) && focus_allows_tracked())
                {
                    auto it = m_nearest.find(kPalSpeciesLayer);
                    if (it != m_nearest.end() && it->second.has_z)
                    {
                        n = &it->second;
                    }
                }
                const double dx = n ? n->wx - px : 0.0, dy = n ? n->wy - py : 0.0;
                const bool real = m_track_kind != TrackSpawn;   // shown at any distance
                if (!n || (!real && std::sqrt(dx * dx + dy * dy) > g_world_marker_range * 100.0))
                {
                    hide_world_mark(m_wm[0]);
                }
                else
                {
                    std::wstring name = display_name(g_track_pal);
                    if (m_track_kind != TrackLive)
                    {
                        name += m_track_kind == TrackRemembered ? L" last seen" : L" spawn";
                    }
                    reqs.push_back({&m_wm[0], n->icon, n->color, n->wx, n->wy, n->wz, std::move(name), true,
                                    static_cast<int>(m_track_kind)});
                }
            }
            // The rest: nearby items. A slot keeps its item while that item stays listed, so
            // icons are not repainted every time the distance order changes.
            if (refresh_world_items(px, py, pz))
            {
                std::unordered_set<uint64_t> wanted, placed;
                for (const auto& it : m_world_items)
                {
                    wanted.insert(it.key);
                }
                for (int i = 1; i <= kWorldItemSlots; ++i)
                {
                    WorldMark& m = m_wm[i];
                    if (m.key && wanted.contains(m.key))
                    {
                        placed.insert(m.key);
                    }
                    else
                    {
                        m.key = 0;
                    }
                }
                int free_slot = 1;
                for (const auto& it : m_world_items)
                {
                    if (!placed.insert(it.key).second)
                    {
                        continue;
                    }
                    while (free_slot <= kWorldItemSlots && m_wm[free_slot].key)
                    {
                        ++free_slot;
                    }
                    if (free_slot > kWorldItemSlots)
                    {
                        break;
                    }
                    m_wm[free_slot].key = it.key;
                }
            }
            for (int i = 1; i <= kWorldItemSlots; ++i)
            {
                WorldMark& m = m_wm[i];
                const WorldItems::Item* item = nullptr;
                for (const auto& it : m_world_items)
                {
                    if (m.key && it.key == m.key)
                    {
                        item = &it;
                        break;
                    }
                }
                if (!item || (m_focus.on && !(item->layer == kCatchLayer && focus_allows_catch())))
                {
                    hide_world_mark(m);
                    continue;
                }
                reqs.push_back({&m, item->icon, {item->r, item->g, item->b, item->a}, item->x, item->y,
                                item->has_z ? item->z : pz,
                                item->label ? world_item_name(item->layer) : std::wstring{}, false});
            }
            if (m_focus.on)
            {
                const FocusAim aim = focus_aim();
                reqs.push_back({&m_wm[kFocusSlot], aim.way_in ? kWaypointIcon : m_focus.icon,
                                aim.way_in ? kWaypointColor : m_focus.color, aim.x, aim.y, aim.has_z ? aim.z : pz,
                                aim.way_in ? std::wstring(L"Way in") : m_focus.name, true});
            }
            else
            {
                hide_world_mark(m_wm[kFocusSlot]);
            }
            place_world_marks(reqs, pc, px, py, pz, yaw, has_yaw);
            for (const auto& r : reqs)
            {
                draw_world_mark(r, pz);
            }
        }

        auto drop_compass_caches() -> void
        {
            m_compass_canvas = nullptr;
            m_compass_canvas_idx = -1;
            m_compass_backing = nullptr;
            m_compass_center = nullptr;
            m_compass_markers.clear();
            m_compass_marker_ix.clear();
            m_compass_chev_l = m_compass_chev_l_slot = nullptr;
            m_compass_chev_r = m_compass_chev_r_slot = nullptr;
            m_compass_behind_cap = m_compass_behind_cap_slot = nullptr;
            for (auto& c : m_compass_chrome)
            {
                c = ChromeState{};
            }
        }

        // Has any terrain capture object we hold been collected? Never dereferences them
        // (slot_live reads the object array by index). A null pointer is "not held", not
        // dead -- so a capture that came up without a component does not respawn forever.
        auto terrain_dead() const -> bool
        {
            return (m_terrain_actor && !slot_live(m_terrain_actor, m_terrain_actor_idx)) ||
                   (m_terrain_comp && !slot_live(m_terrain_comp, m_terrain_comp_idx)) ||
                   (m_terrain_rt && !slot_live(m_terrain_rt, m_terrain_rt_idx));
        }

        // A complete, still-live capture (worth keeping across a HUD rebuild).
        auto terrain_live() const -> bool
        {
            return m_terrain_actor && m_terrain_comp && m_terrain_rt && !terrain_dead();
        }

        // Forget the capture (pointer writes only; never touches the objects) and hold
        // the next spawn back until the world has had a few seconds to settle.
        auto drop_terrain() -> void
        {
            m_terrain_tried = false;
            m_terrain_rewire = false;
            m_terrain_actor = nullptr;
            m_terrain_comp = nullptr;
            m_terrain_rt = nullptr;
            m_terrain_actor_idx = -1;
            m_terrain_comp_idx = -1;
            m_terrain_rt_idx = -1;
            m_terrain_ready_at = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        }

        // Same, for the minimap. world_gone = the pawn/world went (invalidate_world_caches):
        // the capture lives in that world, so drop it. Otherwise only the HUD was rebuilt
        // in the same world: a still-live capture is KEPT and re-shown on the new
        // background -- dropping it used to spawn a second one and leave the first
        // rendering every frame, owned by nobody.
        auto drop_minimap_caches(bool world_gone = false) -> void
        {
            m_minimap_canvas = nullptr;
            m_minimap_canvas_idx = -1;
            m_minimap_frame = nullptr;
            m_minimap_bg = nullptr;
            m_minimap_you = nullptr;
            m_you_arrowed = false;
            m_mm_have_last = false;
            m_mm_pc = nullptr;
            m_minimap_dots.clear();
            m_minimap_dot_slots.clear();
            m_minimap_dot_icon.clear();
            m_minimap_dot_col.clear();
            m_minimap_backs.clear();
            m_minimap_back_slots.clear();
            if (!world_gone && terrain_live())
            {
                m_terrain_rewire = true;
            }
            else
            {
                drop_terrain();
            }
        }

        // WBP_PlayerUI's root canvas -- the always-on gameplay HUD container that
        // holds the compass. FindAllOf also returns the blueprint template (the
        // same trap that once made a census report "2 compasses"), so keep only the live
        // /Engine/Transient instance. Returns its CanvasPanel_Root, or nullptr when
        // the HUD is not up (title screen, loading).
        auto find_player_hud(UObject*& owner) -> UObject*
        {
            std::vector<UObject*> all;
            UObjectGlobals::FindAllOf(STR("WBP_PlayerUI_C"), all);
            owner = nullptr;
            UObject* fallback = nullptr;
            UObject* fallback_owner = nullptr;
            for (auto* ui : all)
            {
                if (!ui || ui->GetFullName().find(STR("/Engine/Transient")) == std::wstring::npos)
                {
                    continue;
                }
                auto** root = ui->GetValuePtrByPropertyNameInChain<UObject*>(STR("CanvasPanel_Root"));
                if (!root || !*root)
                {
                    continue;
                }
                // Prefer the VISIBLE HUD. On a server the game tears down and rebuilds
                // WBP_PlayerUI (respawn / world transition); the old instance lingers, and
                // returning that orphan left the compass parented to a dead widget so its
                // markers silently vanished mid-session (Kenny). If none report visible
                // (e.g. while the world map is open the HUD is hidden), fall back to the
                // first found so the cached canvas is kept rather than dropped.
                Engine::ParamsIsVisible vis{};
                if (Engine::call(ui, L"IsVisible", vis) && vis.ReturnValue)
                {
                    owner = ui;
                    return *root;
                }
                if (!fallback)
                {
                    fallback = *root;
                    fallback_owner = ui;
                }
            }
            owner = fallback_owner;
            return fallback;
        }

        // Shared, throttled HUD-root resolver. find_player_hud is a FindAllOf (a full
        // object-array walk, ~23 ms); the minimap AND compass both need the SAME root
        // every frame, so walk at most ~0.2 Hz and hand both the cached result -- one
        // walk per 5 s instead of two. Each caller still diffs the root's full name
        // against its own cache to detect a HUD rebuild.
        //
        // The cached root is a WBP_PlayerUI child that Palworld GC's on a HUD rebuild, so
        // it can dangle mid-throttle -- and build_compass/build_minimap call GetFullName()
        // on it, which would deref freed memory. Gate the cached return on slot_live()
        // (pointer-safe: derefs the slot index, never the freed pointer); a dead cache
        // forces an immediate re-walk instead of a 5 s stale window.
        //
        // How often to walk: a root that just died is replaced at once. With no HUD at all
        // (title, loading) look again twice a second rather than on every call. A live one
        // is re-confirmed once a minute, and the re-confirm only WALKS when the cached HUD
        // is not the one on screen: its owner reports visible -> it is, keep it. The walk
        // exists for a rebuilt HUD whose old instance lingers alive; that instance is not
        // visible. In play the root never changes (one build across 13 map opens in a
        // measured 20 min session), yet the walk ran every minute regardless: 55-86 ms on
        // the game thread, growing all session (10-14 cost lines). The map hides the HUD
        // too, so a hidden owner while the world map is open is not a reason to walk.
        auto hud_owner_visible() -> bool
        {
            if (!slot_live(m_hud_owner, m_hud_owner_idx))
            {
                return false;
            }
            Engine::ParamsIsVisible vis{};
            return Engine::call(m_hud_owner, L"IsVisible", vis) && vis.ReturnValue;
        }
        auto hud_root() -> UObject*
        {
            const auto now = std::chrono::steady_clock::now();
            const bool cached_live = m_hud_root && slot_live(m_hud_root, m_hud_root_idx);
            const bool just_died = m_hud_root && !cached_live;
            if (cached_live && now >= m_next_hud_walk && (m_map_shown || hud_owner_visible()))
            {
                m_next_hud_walk = now + std::chrono::milliseconds(60000);   // still the one on screen
            }
            if (!just_died && now < m_next_hud_walk)
            {
                return cached_live ? m_hud_root : nullptr;
            }
            {
                PerfMax<long long> perf{m_perf_hud_max_us};
                ++m_perf_hud_n;
                m_hud_root = find_player_hud(m_hud_owner);
            }
            m_hud_root_idx = m_hud_root ? m_hud_root->GetInternalIndex() : -1;
            m_hud_owner_idx = m_hud_owner ? m_hud_owner->GetInternalIndex() : -1;
            m_next_hud_walk = now + (m_hud_root ? std::chrono::milliseconds(60000) : std::chrono::milliseconds(500));
            return m_hud_root;
        }

        // Minimap (#26) SPIKE: prove a persistent widget can live on the gameplay
        // HUD. Draws only the frame -- a dark rounded square top-right with a gold
        // "you" dot at centre -- on WBP_PlayerUI's root canvas. The coordinate
        // transform and layer dots come after this is verified in-game. Same
        // StaticConstructObject + AddChildToCanvas machinery as the map overlay,
        // just parented to a canvas that exists during play rather than the map
        // body's. Lifetime keyed on the HUD root's name like build_panel.
        // Remove any of OUR own canvases left on a POOLED/reused HUD root by a prior open.
        // Palworld reuses WBP_PlayerUI instances, and the minimap/compass rebuild path nulls our
        // canvas pointer WITHOUT detaching the old widget (the comment there assumed the old HUD
        // died -- false for a pooled one) -- so a reused HUD would otherwise carry a 2nd (3rd...)
        // canvas and draw every dot twice (Kenny: a "ghost" doubled effigy on the minimap, gone
        // after a map open/close rebuilds the HUD). Only ever touches the current LIVE root, so
        // it is dangling-safe. Prefix-matched because StaticConstructObject may suffix the name
        // ("_1") while a just-swept canvas still holds it pending GC. Mirrors ensure_layer_canvas.
        auto sweep_stale_hud_canvas(UObject* root, const std::wstring& prefix) -> void
        {
            std::vector<UObject*> stale;
            const int32_t n = Engine::children_count(root);
            for (int32_t i = 0; i < n; ++i)
            {
                UObject* c = Engine::child_at(root, i);
                if (c && Engine::widget_name(c).starts_with(prefix))
                {
                    stale.push_back(c);
                }
            }
            for (UObject* s : stale)
            {
                Engine::ParamsRemoveChild rc{s, false};
                Engine::call(root, L"RemoveChild", rc);
            }
            if (!stale.empty())
            {
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] swept {} stale '{}' canvas(es) off a reused HUD\n"), stale.size(),
                    prefix.c_str());
            }
        }

        auto build_minimap() -> void
        {
            // Same HUD-rebuild hazard as the compass: drop dead caches before any write.
            if (m_minimap_canvas && !slot_live(m_minimap_canvas, m_minimap_canvas_idx))
            {
                drop_minimap_caches();
            }
            if (!g_minimap)
            {
                if (m_minimap_canvas)   // toggled off (F8): hide, keep widgets for re-show
                {
                    Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                    Engine::call(m_minimap_canvas, L"SetVisibility", v);
                }
                return;
            }
            // find_player_hud is a FindAllOf (walks the whole object array). Once the
            // minimap is built, only re-scan at ~2 Hz to catch a HUD rebuild -- the
            // per-frame dot/arrow work uses the cached m_minimap_canvas. This is the
            // difference between us and PalMiniMap, which caches its refs and never
            // scans; the per-frame scan was the ~10 FPS cost.
            const auto now = std::chrono::steady_clock::now();
            if (m_minimap_canvas && now < m_next_hud_scan)
            {
                return;
            }
            m_next_hud_scan = now + std::chrono::milliseconds(5000);   // rebuild-check gate
            UObject* root = hud_root();   // shared throttled walk (compass reuses it)
            if (!root)
            {
                return;
            }
            const std::wstring root_name = root->GetFullName();
            if (m_minimap_canvas)
            {
                if (m_minimap_root_name == root_name)
                {
                    // already built; ensure visible (a prior F8-off may have hidden it)
                    Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                    Engine::call(m_minimap_canvas, L"SetVisibility", v);
                    return;
                }
                drop_minimap_caches();   // HUD rebuilt; canvas + pooled dots reset (a live capture is kept and re-shown)
            }
            auto* canvas_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            if (!canvas_class || !image_class)
            {
                return;
            }
            sweep_stale_hud_canvas(root, L"Lodestone_Minimap");   // drop a leak from a reused HUD
            {
                FStaticConstructObjectParameters params{canvas_class, root};
                params.Name = FName(STR("Lodestone_Minimap"));
                m_minimap_canvas = UObjectGlobals::StaticConstructObject(params);
            }
            if (!m_minimap_canvas)
            {
                return;
            }
            Engine::ParamsAddChildToCanvas add{m_minimap_canvas, nullptr};
            if (!Engine::call(root, L"AddChildToCanvas", add) || !add.ReturnValue)
            {
                m_minimap_canvas = nullptr;
                return;
            }
            UObject* slot = add.ReturnValue;
            m_minimap_canvas_idx = m_minimap_canvas->GetInternalIndex();   // capture live slot for slot_live()
            // 3x3-grid placement (g_minimap_ax/ay), fixed size. Point anchor =>
            // Offsets = {X, Y, Width, Height}; alignment matches the anchor so the
            // margin is measured from that edge and holds at any resolution. A
            // centered axis (0.5) takes a 0 offset -- the margin only makes sense
            // when pushing in from an edge.
            const double ax = g_minimap_ax;
            const double ay = g_minimap_ay;
            const float ox = (ax == 0.0) ? static_cast<float>(g_minimap_ox)
                             : (ax == 1.0) ? static_cast<float>(-g_minimap_ox) : 0.0f;
            const float oy = (ay == 0.0) ? static_cast<float>(g_minimap_oy)
                             : (ay == 1.0) ? static_cast<float>(-g_minimap_oy) : 0.0f;
            Engine::ParamsSetAnchors anch{ax, ay, ax, ay};
            Engine::call(slot, L"SetAnchors", anch);
            Engine::ParamsSetAlignment align{{ax, ay}};
            Engine::call(slot, L"SetAlignment", align);
            Engine::ParamsSetOffsets offs{ox, oy, static_cast<float>(g_minimap_px),
                                          static_cast<float>(g_minimap_px)};
            Engine::call(slot, L"SetOffsets", offs);
            Engine::ParamsSetZOrder z{50};
            Engine::call(slot, L"SetZOrder", z);

            auto add_child = [&](UObject* w) -> UObject* {
                Engine::ParamsAddChildToCanvas a{w, nullptr};
                return (Engine::call(m_minimap_canvas, L"AddChildToCanvas", a) && a.ReturnValue) ? a.ReturnValue
                                                                                                : nullptr;
            };
            // Frame: a gold rounded square filling the container, drawn first (behind).
            // The dark background sits ~3 px inside it, so the gold reads as a border
            // ring -- always visible, even when terrain is blank or off.
            {
                FStaticConstructObjectParameters params{image_class, m_minimap_canvas};
                if (UObject* frame = UObjectGlobals::StaticConstructObject(params))
                {
                    Style::make_round(frame);
                    Engine::ParamsSetColorAndOpacity c{{Style::kAccentR, Style::kAccentG, Style::kAccentB, 0.95f}};
                    Engine::call(frame, L"SetColorAndOpacity", c);
                    Engine::ParamsSetVisibility sv{Engine::Vis_HitTestInvisible};
                    Engine::call(frame, L"SetVisibility", sv);
                    if (UObject* fslot = add_child(frame))
                    {
                        Engine::ParamsSetAnchors fa{0, 0, 1, 1};
                        Engine::call(fslot, L"SetAnchors", fa);
                        Engine::ParamsSetOffsets fo{0.0f, 0.0f, 0.0f, 0.0f};
                        Engine::call(fslot, L"SetOffsets", fo);
                    }
                    m_minimap_frame = frame;
                }
            }
            // Background: dark rounded square, inset 3 px so the frame shows as a border.
            {
                FStaticConstructObjectParameters params{image_class, m_minimap_canvas};
                if (UObject* bg = UObjectGlobals::StaticConstructObject(params))
                {
                    Style::make_round(bg);
                    Engine::ParamsSetColorAndOpacity c{{0.04f, 0.05f, 0.07f, 0.90f}};
                    Engine::call(bg, L"SetColorAndOpacity", c);
                    Engine::ParamsSetVisibility sv{Engine::Vis_HitTestInvisible};
                    Engine::call(bg, L"SetVisibility", sv);
                    if (UObject* bslot = add_child(bg))
                    {
                        // stretch anchor => Offsets = {Left, Top, Right, Bottom} margins
                        Engine::ParamsSetAnchors fa{0, 0, 1, 1};
                        Engine::call(bslot, L"SetAnchors", fa);
                        Engine::ParamsSetOffsets fo{3.0f, 3.0f, 3.0f, 3.0f};
                        Engine::call(bslot, L"SetOffsets", fo);
                    }
                    m_minimap_bg = bg;
                    // Live terrain (its world actor survives HUD rebuilds) fills the bg.
                    // Wrap the RT in M_CapturedMaterial -- a raw RT brush renders yellow.
                    if (m_terrain_rt)
                    {
                        if (!wrap_rt_in_material(bg, m_terrain_rt))
                        {
                            Engine::ParamsSetBrushResourceObject tb{m_terrain_rt};
                            Engine::call(bg, L"SetBrushResourceObject", tb);
                        }
                        Style::make_image(bg, g_minimap_px);
                        const float tb = static_cast<float>(g_terrain_brightness);
                        Engine::ParamsSetColorAndOpacity w{{tb, tb, tb, 1.0f}};
                        Engine::call(bg, L"SetColorAndOpacity", w);
                    }
                }
            }
            // "You": centre marker. Built as a gold dot so it is visible immediately;
            // tick_minimap upgrades it to the vanilla player arrow (T_icon_map_player)
            // once icons have loaded and rotates it to the player's facing.
            {
                FStaticConstructObjectParameters params{image_class, m_minimap_canvas};
                if (UObject* me = UObjectGlobals::StaticConstructObject(params))
                {
                    Style::make_round(me);
                    Engine::ParamsSetColorAndOpacity c{{1.0f, 0.82f, 0.15f, 1.0f}};
                    Engine::call(me, L"SetColorAndOpacity", c);
                    Engine::ParamsSetVisibility sv{Engine::Vis_HitTestInvisible};
                    Engine::call(me, L"SetVisibility", sv);
                    if (UObject* mslot = add_child(me))
                    {
                        Engine::ParamsSetAnchors ca{0.5, 0.5, 0.5, 0.5};
                        Engine::call(mslot, L"SetAnchors", ca);
                        Engine::ParamsSetAlignment cal{{0.5, 0.5}};
                        Engine::call(mslot, L"SetAlignment", cal);
                        Engine::ParamsSetOffsets co{0.0f, 0.0f, 22.0f, 22.0f};
                        Engine::call(mslot, L"SetOffsets", co);
                        m_minimap_you = me;
                    }
                }
            }
            m_minimap_root_name = root_name;
            if (!m_minimap_logged)
            {
                Output::send<LogLevel::Default>(STR("[Lodestone] minimap frame built on {}\n"), root_name);
                m_minimap_logged = true;
            }
        }

        // Verify a ProcessEvent param struct's offsets against the reflected function
        // before calling it. ProcessEvent copies the struct raw, so a wrong layout
        // corrupts the frame silently instead of failing -- the mod already paid for
        // that lesson on OpenLevel. Logs and returns false on any mismatch.
        auto verify_params(UObject* obj, const wchar_t* fn_name,
                           std::initializer_list<std::pair<const wchar_t*, int32_t>> expect) -> bool
        {
            if (!obj)
            {
                return false;
            }
            UFunction* fn = obj->GetFunctionByNameInChain(FName(fn_name, FNAME_Find));
            if (!fn)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] terrain: {} not found\n"),
                                                std::wstring(fn_name));
                return false;
            }
            for (const auto& [name, want] : expect)
            {
                int32_t got = -1;
                for (FProperty* p : fn->ForEachProperty())
                {
                    if (p->GetName() == name)
                    {
                        got = p->GetOffset_Internal();
                        break;
                    }
                }
                if (got != want)
                {
                    Output::send<LogLevel::Warning>(
                        STR("[Lodestone] terrain: {}::{} @ {:#x}, expected {:#x} -- NOT calling\n"),
                        std::wstring(fn_name), std::wstring(name), got, want);
                    return false;
                }
            }
            return true;
        }

        // capture camera height now lives in g_terrain_height (sweepable via settings)

        // One-shot: create the render target, spawn a top-down SceneCapture2D, point
        // it at the render target, and show that on the minimap background. Every
        // ProcessEvent path is offset-verified first. Gated behind g_minimap_terrain.
        //
        // SHELVED 2026-07-18 with a PRECISE finding (was "flat yellow, needs ShowFlags").
        // The yellow is NOT the capture. Round-2/3 ruled the capture out: BaseColor (no
        // fog/lighting) is still yellow; readback confirms Ortho + renderMode=1 +
        // maxview=-1 + bAlwaysPersistRenderingState + a forced CaptureScene() all applied;
        // the actor logs pitch=-90 (looking straight down). The decisive test: clearing
        // the RT to MAGENTA left the minimap bg YELLOW -- so the widget never shows our RT
        // at all. Showing a UTextureRenderTarget2D directly via UImage::SetBrushResourceObject
        // does not display on this build (yellow is the broken-RT fallback). This is why
        // PalMiniMap wraps its RT in a MATERIAL. NEXT ATTEMPT: a UMaterialInstanceDynamic
        // over a base material with a texture parameter (a UI TextureSample material --
        // Palworld's character-preview UI samples a capture RT, a candidate to reuse) ->
        // SetTextureParameterValue(param, RT) -> SetBrushResourceObject(the material).
        // Wrap a render target in the vanilla M_CapturedMaterial and set it as `image`'s
        // brush, so the RT actually displays (a raw RT brush renders flat yellow here).
        // Returns false if the material or any reflected step is unavailable -- the caller
        // then falls back to the raw-RT brush.
        auto wrap_rt_in_material(UObject* image, UObject* rt) -> bool
        {
            if (!image || !rt)
            {
                return false;
            }
            if (!m_captured_material)
            {
                m_captured_material = load_object_by_path(
                    STR("/Game/Pal/Blueprint/UI/SceneCaptureWidget/M_CapturedMaterial.M_CapturedMaterial"));
            }
            if (!m_captured_material)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] terrain: M_CapturedMaterial not found\n"));
                return false;
            }
            // Point the brush at the base material, then mint a dynamic instance to parameterise.
            Engine::ParamsSetBrushFromMaterial sbm{m_captured_material};
            if (!Engine::call(image, L"SetBrushFromMaterial", sbm))
            {
                return false;
            }
            Engine::ParamsGetDynamicMaterial gdm{};
            if (!Engine::call(image, L"GetDynamicMaterial", gdm) || !gdm.ReturnValue)
            {
                return false;
            }
            // Feed the render target into the material's "RenderTarget" texture parameter.
            if (!verify_params(gdm.ReturnValue, L"SetTextureParameterValue",
                               {{L"ParameterName", 0x00}, {L"Value", 0x08}}))
            {
                return false;
            }
            Engine::ParamsSetTextureParameterValue stp{};
            stp.ParameterName = FName(STR("RenderTarget"), FNAME_Add);
            stp.Value = rt;
            return Engine::call(gdm.ReturnValue, L"SetTextureParameterValue", stp);
        }

        // pc = the controller player_pose just validated (it answered K2_GetPawn with a
        // pawn this frame). It is the world context for the render target and the spawn,
        // so both land in the live world. A FindFirstOf here could return the title
        // screen's controller while the world is being entered, putting the capture in a
        // world that is torn down a moment later.
        auto init_terrain(double px, double py, double pz, UObject* pc) -> void
        {
            m_terrain_tried = true;
            auto* krl = UObjectGlobals::StaticFindObject<UObject*>(
                nullptr, nullptr, STR("/Script/Engine.Default__KismetRenderingLibrary"));
            auto* gps = UObjectGlobals::StaticFindObject<UObject*>(
                nullptr, nullptr, STR("/Script/Engine.Default__GameplayStatics"));
            auto* cap_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/Engine.SceneCapture2D"));
            if (!krl || !gps || !cap_class || !pc)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] terrain: missing CDO/class/controller\n"));
                return;
            }

            // 1) render target
            if (!verify_params(krl, L"CreateRenderTarget2D",
                               {{L"WorldContextObject", 0x00}, {L"Width", 0x08}, {L"Height", 0x0C},
                                {L"Format", 0x10}, {L"ClearColor", 0x14}, {L"ReturnValue", 0x28}}))
            {
                return;
            }
            Engine::ParamsCreateRenderTarget2D crt{};
            crt.WorldContextObject = pc;
            crt.Width = 512;
            crt.Height = 512;
            crt.Format = 2;   // RTF_RGBA8
            crt.ClearColor = {0.0f, 0.0f, 0.0f, 1.0f};
            Engine::call(krl, L"CreateRenderTarget2D", crt);
            if (!crt.ReturnValue)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] terrain: CreateRenderTarget2D returned null\n"));
                return;
            }
            m_terrain_rt = crt.ReturnValue;
            m_terrain_rt_idx = m_terrain_rt->GetInternalIndex();

            // 2) spawn the capture actor (deferred so we can configure before it runs)
            if (!verify_params(gps, L"BeginDeferredActorSpawnFromClass",
                               {{L"WorldContextObject", 0x00}, {L"actorClass", 0x08},
                                {L"SpawnTransform", 0x10}, {L"collisionHandlingOverride", 0x70},
                                {L"Owner", 0x78}, {L"ReturnValue", 0x80}}) ||
                !verify_params(gps, L"FinishSpawningActor",
                               {{L"Actor", 0x00}, {L"SpawnTransform", 0x10}, {L"ReturnValue", 0x70}}))
            {
                m_terrain_rt = nullptr;
                return;
            }
            Engine::FTransform_ xf{};
            xf.TX = px;
            xf.TY = py;
            xf.TZ = pz + g_terrain_height;
            Engine::ParamsBeginDeferredActorSpawn beg{};
            beg.WorldContextObject = pc;
            beg.ActorClass = cap_class;
            beg.SpawnTransform = xf;
            beg.CollisionHandlingOverride = 1;   // AlwaysSpawn
            Engine::call(gps, L"BeginDeferredActorSpawnFromClass", beg);
            if (!beg.ReturnValue)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] terrain: spawn returned null\n"));
                m_terrain_rt = nullptr;
                return;
            }
            m_terrain_actor = beg.ReturnValue;
            m_terrain_actor_idx = m_terrain_actor->GetInternalIndex();

            // 3) configure the capture component (direct property writes, no ProcessEvent)
            if (auto** comp = m_terrain_actor->GetValuePtrByPropertyNameInChain<UObject*>(STR("CaptureComponent2D"));
                comp && *comp)
            {
                m_terrain_comp = *comp;
                m_terrain_comp_idx = m_terrain_comp->GetInternalIndex();
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("ProjectionType")))
                    *v = 1;   // Orthographic
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<float>(STR("OrthoWidth")))
                    *v = static_cast<float>(2.0 * g_minimap_range_uu);
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<UObject*>(STR("TextureTarget")))
                    *v = m_terrain_rt;
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CaptureSource")))
                    *v = static_cast<uint8_t>(g_terrain_source);
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("bCaptureEveryFrame")))
                    *v = 1;
                // Keep the capture's rendering state alive between frames. Without this a
                // capture frequently renders an EMPTY scene (flat colour) -- the classic
                // cause of a SceneCapture that "does nothing". Prime suspect for the yellow,
                // since even BaseColor (no fog/lighting) came back flat.
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("bAlwaysPersistRenderingState")))
                    *v = 1;
                // Render ALL scene primitives (PRM_RenderScenePrimitives=1). A show-only
                // WHITELIST (mode 2, landscape+foliage+decals) was tried to suppress the boxes
                // and it made the map UNRECOGNISABLE: anything unlisted -- the OCEAN/water
                // bodies, structures, unstreamed chunks -- rendered as black voids, so the
                // minimap looked like a patchwork of a different place (Kenny: "I don't know
                // where this is, the ocean isn't even around"). The boxes were never a
                // primitive-filtering problem: they were BaseColor(7) showing no albedo for
                // emissive materials. Lit FinalColorLDR fixes them at the source, so render
                // everything and let the capture look like the world.
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("PrimitiveRenderMode")))
                    *v = 1;
                // Unlimited view distance so the ground below is never far-clipped.
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<float>(STR("MaxViewDistanceOverride")))
                    *v = -1.0f;
                m_terrain_ortho = 2.0 * g_minimap_range_uu;
                // Exposure = EV bias only, method LEFT AT the capture default. Forcing
                // AEM_Manual (method=2) blacked the capture out entirely (Kenny: "minimap
                // went black") -- manual exposure derives brightness from camera EV100 with
                // no metering, and this capture's base sits near zero, so a bias of a few
                // stops can't lift it. The default (auto) method renders the terrain (the
                // visible blue relief), so keep it and only nudge the bias.
                // FPostProcessSettings (this build, offsets from CXXHeaderDump):
                //   bOverride_AutoExposureBias = bit5 (0x20) @0x0009
                //   AutoExposureBias (EV stops)             @0x047C
                if (auto* pp = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("PostProcessSettings")))
                {
                    pp[0x0009] |= 0x20;   // bOverride_AutoExposureBias
                    *reinterpret_cast<float*>(pp + 0x047C) = static_cast<float>(g_terrain_exposure);
                    // Start from the day value; update_terrain_exposure eases in the night
                    // boost from here if it turns out to be night.
                    m_terrain_ev = g_terrain_exposure;
                    m_terrain_ev_applied = g_terrain_exposure;
                    m_terrain_night = false;
                    m_next_night_check = {};
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] terrain exposure: method={} (default) bias={:.2f}\n"),
                        static_cast<int>(pp[0x002A]), *reinterpret_cast<float*>(pp + 0x047C));
                }
                // Read the values back so the log proves what actually stuck vs a silently
                // ignored write, and dump a VANILLA capture (menu/Pal preview) to diff.
                auto rd8 = [&](const wchar_t* n) -> int {
                    auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(n);
                    return v ? static_cast<int>(*v) : -1;
                };
                auto rdf = [&](const wchar_t* n) -> float {
                    auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<float>(n);
                    return v ? *v : -999.0f;
                };
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] terrain readback: source={} proj={} everyFrame={} renderMode={} "
                        "ortho={:.0f} maxview={:.0f} height={:.0f}\n"),
                    rd8(L"CaptureSource"), rd8(L"ProjectionType"), rd8(L"bCaptureEveryFrame"),
                    rd8(L"PrimitiveRenderMode"), rdf(L"OrthoWidth"), rdf(L"MaxViewDistanceOverride"),
                    g_terrain_height);
                std::vector<UObject*> caps;
                UObjectGlobals::FindAllOf(STR("SceneCaptureComponent2D"), caps);
                int shown = 0;
                for (auto* c : caps)
                {
                    if (!c || c == m_terrain_comp)
                    {
                        continue;
                    }
                    auto rv = [&](const wchar_t* n) -> int {
                        auto* v = c->GetValuePtrByPropertyNameInChain<uint8_t>(n);
                        return v ? static_cast<int>(*v) : -1;
                    };
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] terrain: vanilla capture source={} proj={} renderMode={} everyFrame={} {}\n"),
                        rv(L"CaptureSource"), rv(L"ProjectionType"), rv(L"PrimitiveRenderMode"),
                        rv(L"bCaptureEveryFrame"), c->GetFullName());
                    if (++shown >= 3)
                    {
                        break;
                    }
                }
            }

            // 4) finish the deferred spawn
            Engine::ParamsFinishSpawningActor fin{};
            fin.Actor = m_terrain_actor;
            fin.SpawnTransform = xf;
            Engine::call(gps, L"FinishSpawningActor", fin);

            // 5) show the render target on the minimap background
            show_terrain_on_bg();
            Output::send<LogLevel::Default>(STR("[Lodestone] terrain: SceneCapture2D spawned + wired\n"));
        }

        // Show the capture's render target on the minimap background, wrapped in a
        // material. A raw RT via SetBrushResourceObject renders flat yellow on this build;
        // the vanilla M_CapturedMaterial (UI material whose texture param is
        // "RenderTarget") displays it correctly -- the same trick PalMiniMap uses.
        // make_image flips the brush draw type RoundedBox->Image without touching the
        // material resource. Also re-run after a HUD rebuild around a live capture.
        auto show_terrain_on_bg() -> void
        {
            if (!m_minimap_bg || !m_terrain_rt)
            {
                return;
            }
            bool wrapped = wrap_rt_in_material(m_minimap_bg, m_terrain_rt);
            if (!wrapped)
            {
                // Fallback: raw RT (yellow, but proves the capture path is alive).
                Engine::ParamsSetBrushResourceObject tb{m_terrain_rt};
                Engine::call(m_minimap_bg, L"SetBrushResourceObject", tb);
            }
            Style::make_image(m_minimap_bg, g_minimap_px);
            const float tb = static_cast<float>(g_terrain_brightness);
            Engine::ParamsSetColorAndOpacity w{{tb, tb, tb, 1.0f}};
            Engine::call(m_minimap_bg, L"SetColorAndOpacity", w);
            Output::send<LogLevel::Default>(
                STR("[Lodestone] terrain: RT on bg (material-wrapped={})\n"), wrapped ? 1 : 0);
        }

        // Per-tick: keep the capture straight above the player, looking down, and
        // track zoom changes into OrthoWidth. Verified once in init; K2_TeleportTo has
        // no out-param so it is safe to call without re-verifying each frame.
        // The half-width the minimap actually shows: the user's F9/F10 base range
        // scaled by the live auto-zoom multiplier. Everything that renders (dot
        // scale, bounds cull, terrain OrthoWidth) reads this, not the raw base.
        auto effective_range_uu() const -> double { return g_minimap_range_uu * m_auto_zoom; }

        // Day/night exposure for the terrain capture. The capture is lit, so it is as dark
        // as the night it photographs: one exposure bias tuned to make nights readable blew
        // out the days, and one tuned for the days left nights black. Ask the game whether
        // it is night (every 5 s) and ease the bias between MinimapTerrainExposure and that
        // plus MinimapTerrainNightBoost, so dusk and dawn fade rather than snap. The write
        // is one float in the capture's post-process settings, and only when it has moved.
        auto update_terrain_exposure() -> void
        {
            if (!m_terrain_comp || terrain_dead())
            {
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now < m_next_exposure_tick)
            {
                return;
            }
            m_next_exposure_tick = now + std::chrono::milliseconds(250);
            UObject* const night_ctx = live_mm_pc();
            if (now >= m_next_night_check && night_ctx)
            {
                m_next_night_check = now + std::chrono::seconds(5);
                auto* util =
                    UObjectGlobals::StaticFindObject(nullptr, nullptr, STR("/Script/Pal.Default__PalUtility"));
                struct
                {
                    UObject* WorldContextObject{};   // 0x00
                    bool ReturnValue{};              // 0x08
                } q{night_ctx, false};
                if (util && Engine::call(util, L"IsNight", q) && q.ReturnValue != m_terrain_night)
                {
                    m_terrain_night = q.ReturnValue;
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] terrain exposure: {} -> bias {:.1f} EV\n"),
                        m_terrain_night ? STR("night") : STR("day"),
                        g_terrain_exposure + (m_terrain_night ? g_terrain_night_boost : 0.0));
                }
            }
            const double target = g_terrain_exposure + (m_terrain_night ? g_terrain_night_boost : 0.0);
            m_terrain_ev += (target - m_terrain_ev) * 0.06;   // ~4 s to settle at 4 steps/s
            if (std::abs(target - m_terrain_ev) < 0.01)
            {
                m_terrain_ev = target;
            }
            // Write when it has moved a visible amount, or to land exactly on the target.
            const bool landing = m_terrain_ev == target && m_terrain_ev_applied != target;
            if (std::abs(m_terrain_ev - m_terrain_ev_applied) < 0.02 && !landing)
            {
                return;
            }
            if (auto* pp = m_terrain_comp->GetValuePtrByPropertyNameInChain<uint8_t>(STR("PostProcessSettings")))
            {
                *reinterpret_cast<float*>(pp + 0x047C) = static_cast<float>(m_terrain_ev);   // AutoExposureBias
                m_terrain_ev_applied = m_terrain_ev;
            }
        }

        auto tick_terrain(double px, double py, double pz, double cam_yaw) -> void
        {
            if (!m_terrain_actor)
            {
                return;
            }
            if (terrain_dead())
            {
                // The world (or GC) took the capture, its component or its render target.
                // Touching it now is the 0x8c crash; forget it and spawn a fresh one once
                // the world has settled.
                Output::send<LogLevel::Warning>(
                    STR("[Lodestone] terrain: capture objects dead -- dropped, will respawn\n"));
                // Part of it may still stand (the actor without its target): destroy that
                // rather than leave it parked. Safe here for the same reason as the
                // toggled-off path: game thread, and player_pose just confirmed the world.
                if (slot_live(m_terrain_actor, m_terrain_actor_idx))
                {
                    struct
                    {
                    } noargs;
                    Engine::call(m_terrain_actor, L"K2_DestroyActor", noargs);
                }
                drop_terrain();
                return;
            }
            Engine::ParamsTeleportTo tp{};
            tp.DestLocation = {px, py, pz + g_terrain_height};
            tp.DestRotation = {-90.0, cam_yaw, 0.0};   // pitch down, yaw spins the capture
            Engine::call(m_terrain_actor, L"K2_TeleportTo", tp);
            const double want_ortho = 2.0 * effective_range_uu();
            if (m_terrain_comp && m_terrain_ortho != want_ortho)
            {
                if (auto* v = m_terrain_comp->GetValuePtrByPropertyNameInChain<float>(STR("OrthoWidth")))
                    *v = static_cast<float>(want_ortho);
                m_terrain_ortho = want_ortho;
            }
            // No forced CaptureScene here. bCaptureEveryFrame already captures every frame,
            // through the engine's own list, which holds the component weakly and skips a
            // dead one. The forced call went through our raw pointer: once the render target
            // was collected it queued a capture with a null target resource, and the render
            // thread crashed writing 0x8c (four times on 2026-10-14, once on 07-21). It also
            // rendered the scene twice per tick. (It was added in the July "flat yellow"
            // hunt, whose real cause was the raw-RT brush -- fixed by the material wrap.)
            update_terrain_exposure();
            // One-shot: confirm the actor really points down (pitch ~ -90) a few frames in.
            if (m_terrain_rot_log < 3)
            {
                ++m_terrain_rot_log;
                Engine::ParamsGetActorRotation gr{};
                if (Engine::call(m_terrain_actor, L"K2_GetActorRotation", gr))
                {
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] terrain: capture actor rot pitch={:.0f} yaw={:.0f} roll={:.0f}\n"),
                        gr.ReturnValue.Pitch, gr.ReturnValue.Yaw, gr.ReturnValue.Roll);
                }
            }
        }

        // Apply the minimap hotkey requests (set on the input thread) on the game
        // thread. Called from whichever loop drives the minimap.
        auto handle_minimap_input() -> void
        {
            if (m_minimap_toggle_req.exchange(false))   // F8
            {
                g_minimap = !g_minimap;
                save_settings();
            }
            if (int z = m_minimap_zoom_req.exchange(0); z != 0)   // F9/F10, 1.25x per step
            {
                // Floor at 4000 uu (40 m radius). The terrain is a LIVE SceneCapture, so
                // real 3-D pals near the player render into it; zooming in shrinks OrthoWidth
                // and those pals balloon. 40 m keeps them small (unlike PalMiniMap, which
                // captures terrain only + draws pal ICONS, our capture is the whole scene).
                // Ceiling 20000 uu (200 m), down from 150000 (1.5 km). Every F10 step MULTIPLIES
                // and persists, so the base range crept to 251 m -- the minimap then framed a 6x
                // wider area than PalMiniMap ("showing a different part of the map") and the
                // capture had to render a 503 m ortho every frame (~48 ms tick). 200 m is past
                // any useful navigation range and keeps both problems out of reach.
                g_minimap_range_uu = std::clamp(g_minimap_range_uu * std::pow(1.25, z), 4000.0, 20000.0);
                save_settings();
            }
            if (m_minimap_rotate_req.exchange(false))   // F6
            {
                g_minimap_rotate = !g_minimap_rotate;
                save_settings();
            }
            if (m_compass_toggle_req.exchange(false))   // F7
            {
                g_compass = !g_compass;
                save_settings();
            }
            if (m_f4_req.exchange(false))
            {
                if (m_focus.on)
                {
                    save_way_in_here();
                }
                else if (g_debug)
                {
                    census_spawners();
                }
            }
            if (m_focus_req.exchange(false))
            {
                toggle_focus();
            }
        }

        // Access-violation filter: swallow AVs (a dangling UObject touched during world
        // teardown), let everything else -- including C++ exceptions -- propagate.
        static auto minimap_av_filter(unsigned int code) -> int
        {
            return code == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
        }

        // SEH layer of the per-frame minimap driver. An access violation here means we
        // touched a freed object as the world tore down (the crash on leaving a server)
        // -- skip the frame instead of crashing the game. MSVC forbids __try in a
        // function with C++ objects needing unwind, so this scope has none; the work is
        // in the called functions, and a real C++ throw (ProcessEvent not available)
        // passes through to minimap_frame's catch.
        auto minimap_frame_seh() -> void
        {
            __try
            {
                const auto f0 = std::chrono::steady_clock::now();
                handle_minimap_input();
                // Live nearest scan for the actor layers (eggs/dungeons/lucky) + lucky range
                // alert. Self-throttled round-robin (one FindAllOf per fire), ungated by the
                // compass toggle so the alert fires while walking; the compass tick injects the
                // results into m_nearest so eggs that spawn nearby show WITHOUT a map open.
                refresh_live_nearest();
                // Compass FIRST. It is the primary nav tool and default-on; the minimap is
                // default-off and the more teardown-fragile of the two (SceneCapture actor,
                // dense dot pool). Running the compass ahead of the minimap means a
                // minimap-side AV can't starve it via the shared __except below -- on a
                // server the strip had been dying because a fault after tick_minimap skipped
                // build_compass/tick_compass_strip every frame.
                tick_focus();
                build_compass();
                tick_compass_strip();
                build_world_marks();
                tick_world_marks();
                // Time build vs tick separately to see which carries the residual cost
                // (periodic FindAllOf in build, or per-frame work in tick). Only trivial
                // locals here -- the MSVC __try rule forbids objects needing unwind; the
                // Output::send lives in minimap_frame() below.
                const auto t0 = std::chrono::steady_clock::now();
                build_minimap();
                const auto t1 = std::chrono::steady_clock::now();
                tick_minimap();
                const auto t2 = std::chrono::steady_clock::now();
                const long long bus = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
                const long long tus = std::chrono::duration_cast<std::chrono::microseconds>(t2 - t1).count();
                if (bus > m_mm_build_max)
                {
                    m_mm_build_max = bus;
                }
                if (tus > m_mm_tick_max)
                {
                    m_mm_tick_max = tus;
                }
                const long long fus = std::chrono::duration_cast<std::chrono::microseconds>(t2 - f0).count();
                if (fus > m_perf_frame_max_us)
                {
                    m_perf_frame_max_us = fus;
                }
                // Heartbeat: stamp ONLY after the whole body completes cleanly. If any call
                // above AV'd (server world teardown), the __except skips this and
                // m_last_frame_hook goes stale within ~1 s -> tick_map's fallback takes over
                // driving input + compass. Stamping at hook ENTRY (the old spot) made a
                // fires-but-faults hook look alive forever, suppressing the fallback and
                // freezing the compass on a server -- F7 was never consumed (Kenny).
                stamp_frame_hook();
            }
            __except (minimap_av_filter(GetExceptionCode()))
            {
            }
        }

        // C++ layer: a reflected call can throw "ProcessEvent not available" during a
        // transition, and UE4SS removes a hook for good on any escaping exception -- so
        // catch it and keep the per-frame hook alive.
        auto minimap_frame() -> void
        {
            // The heartbeat (m_last_frame_hook) is stamped inside minimap_frame_seh AFTER the
            // body completes, NOT here at entry -- so a hook that fires but faults every frame
            // reads as stalled and tick_map's fallback rescues the compass (the server bug).
            //
            // The state lock is held for the whole frame (see m_state_mx). If the map tick has
            // it -- placing dots on a map open, when the HUD is hidden anyway -- skip this
            // frame rather than wait. The hook itself is healthy, so keep the heartbeat fresh:
            // a stale one would start the update thread's fallback driver for nothing.
            std::unique_lock<std::mutex> state(m_state_mx, std::try_to_lock);
            if (!state.owns_lock())
            {
                stamp_frame_hook();
                return;
            }
            try
            {
                minimap_frame_seh();
                // Report the worst build/tick cost each ~5 s window (string work lives
                // here, outside the __try). First window is skipped (maxes not seeded).
                const auto now = std::chrono::steady_clock::now();
                if (g_debug && g_minimap && now >= m_mm_next_log)
                {
                    if (m_mm_next_log.time_since_epoch().count() != 0)
                    {
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] minimap perf: build max {}us, tick max {}us (5s)\n"),
                            m_mm_build_max, m_mm_tick_max);
                    }
                    m_mm_next_log = now + std::chrono::seconds(5);
                    m_mm_build_max = 0;
                    m_mm_tick_max = 0;
                }
                // Cost summary, one line per 5 minutes. First window is skipped: it
                // spans the title screen and world load, which are not play.
                if (now >= m_perf_next_log)
                {
                    const long long tick_us = m_perf_tick_max_us.exchange(0);
                    const long long find_us = m_perf_find_map_max_us.exchange(0);
                    const long long map_us = m_perf_map_frame_max_us.exchange(0);
                    if (m_perf_next_log.time_since_epoch().count() != 0)
                    {
                        // "x N" = how many times that walk ran in the window; "kinds" = which
                        // live kinds the worst live scan handled (1 egg, 2 dungeon, 4 schematic,
                        // 8 Pals), so a slow one can be pinned on a layer.
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] cost, worst single call in 5 min: HUD frame {}us (live scan {}us kinds "
                                "{}, HUD walk {}us x{}, player lookup {}us x{}); map frame {}us (game thread); "
                                "update tick {}us (find_map {}us){}\n"),
                            m_perf_frame_max_us, m_perf_live_max_us, m_perf_live_kinds, m_perf_hud_max_us,
                            m_perf_hud_n, m_perf_pc_max_us, m_perf_pc_n, map_us, tick_us, find_us,
                            m_map_fallback ? STR(" [FALLBACK: update thread drives map]") : STR(""));
                    }
                    m_perf_next_log = now + std::chrono::seconds(300);
                    m_perf_frame_max_us = 0;
                    m_perf_live_max_us = 0;
                    m_perf_live_kinds = 0;
                    m_perf_hud_max_us = 0;
                    m_perf_hud_n = 0;
                    m_perf_pc_max_us = 0;
                    m_perf_pc_n = 0;
                }
            }
            catch (...)
            {
            }
        }

        // Fill the minimap with your toggled-on layers as dots placed relative to the
        // player. Two orientations: ROTATE (player-forward = up, the dot field spins by
        // your yaw, "you" arrow fixed up) or NORTH-UP (map fixed, arrow rotates). The
        // arrow + terrain-follow run every call so they are smooth; the dot relayout,
        // which walks every on-layer's points, is throttled. World +X = east, +Y =
        // north; screen +y is down, hence the sy flip.
        auto tick_minimap() -> void
        {
            if (!g_minimap || !m_minimap_canvas)
            {
                return;
            }
            if (!slot_live(m_minimap_canvas, m_minimap_canvas_idx))
            {
                drop_minimap_caches();   // HUD died since build_minimap; next build re-attaches
                return;
            }
            double px = 0, py = 0, pz = 0, yaw = 0, speed = -1.0;
            bool has_yaw = false;
            if (!player_pose(px, py, pz, yaw, has_yaw, &speed))   // one PC+pawn walk, not two
            {
                return;
            }
            const bool rotate = g_minimap_rotate && has_yaw;

            // Speed-based auto-zoom. Prefer the pawn's TRUE velocity (accurate, no
            // teleport/dt/stutter spikes); fall back to a frame-to-frame position delta
            // only if GetVelocity is unavailable. Ramp a target multiplier from 1x (at
            // rest / walk) to g_minimap_autozoom_max (mount/glider speed), then ease
            // m_auto_zoom toward it so zoom in/out glides. Multiply only -- the F9/F10
            // base range is never overwritten.
            double az_target = 1.0;
            {
                const auto snow = std::chrono::steady_clock::now();
                double inst = speed;   // -1 when GetVelocity failed
                if (inst < 0.0)
                {
                    // Fallback path: infer speed from the world-position delta. Skip gaps
                    // > 0.5 s (minimap toggled, HUD rebuild, fast-travel) so a teleport-
                    // sized delta can't spike speed and flash the zoom out.
                    if (m_mm_speed_have)
                    {
                        const double dt = std::chrono::duration<double>(snow - m_mm_speed_t).count();
                        inst = (dt > 0.0 && dt < 0.5) ? std::hypot(px - m_mm_speed_px, py - m_mm_speed_py) / dt
                                                      : m_mm_speed;   // gap: hold last
                    }
                    else
                    {
                        inst = 0.0;
                    }
                }
                m_mm_speed += (inst - m_mm_speed) * 0.25;   // light EMA smooths per-frame jitter
                m_mm_speed_px = px;
                m_mm_speed_py = py;
                m_mm_speed_t = snow;
                m_mm_speed_have = true;
                if (g_minimap_autozoom)
                {
                    // ~150 uu/s (1.5 m/s) reads as "moving"; ~1400 uu/s (mount/glider)
                    // is full zoom-out. Linear ramp between = the walk<run<fly tiers.
                    constexpr double kMoveLo = 150.0, kMoveHi = 1400.0;
                    const double t = std::clamp((m_mm_speed - kMoveLo) / (kMoveHi - kMoveLo), 0.0, 1.0);
                    az_target = 1.0 + (g_minimap_autozoom_max - 1.0) * t;
                }
            }
            m_auto_zoom += (az_target - m_auto_zoom) * 0.15;   // ~0.4 s settle at 30 fps
            const bool zoom_animating = std::abs(az_target - m_auto_zoom) > 0.003;

            // Idle-skip: standing still needs no minimap update -- otherwise the
            // per-frame arrow SetRenderTransformAngle invalidates Slate every frame,
            // the residual "hit when the minimap is up". Compare against the last pose
            // we actually DREW (not the previous frame) so slow drift still accumulates
            // to an update; any real walking/turning exceeds the epsilon at once. Also
            // stay awake while the auto-zoom is still easing so the relayout tracks it.
            const bool idle = m_mm_have_last && !zoom_animating && std::abs(px - m_mm_last_px) < 2.0 &&
                              std::abs(py - m_mm_last_py) < 2.0 &&
                              (!has_yaw || std::abs(yaw - m_mm_last_yaw) < 0.3);

            // Terrain spawns, moves and re-exposes a scene capture: GAME THREAD ONLY. The
            // update-thread fallback drives this function during load hitches, which is
            // exactly when the world is being built or torn down -- there the minimap shows
            // its dots without terrain until the per-frame hook is back.
            const bool on_game_thread = GetCurrentThreadId() == m_game_tid.load(std::memory_order_relaxed);
            if (g_minimap_terrain && !on_game_thread)
            {
                if (!m_terrain_offthread_logged)
                {
                    m_terrain_offthread_logged = true;
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone] terrain: skipped while the update thread drives the minimap\n"));
                }
            }
            else if (g_minimap_terrain)   // opt-in live terrain capture behind the dots
            {
                UObject* const terrain_pc = live_mm_pc();
                if (!m_terrain_tried && terrain_pc && std::chrono::steady_clock::now() >= m_terrain_ready_at)
                {
                    init_terrain(px, py, pz, terrain_pc);
                }
                else if (m_terrain_rewire && terrain_live())
                {
                    // HUD rebuilt around a capture that is still alive: show it again
                    m_terrain_rewire = false;
                    show_terrain_on_bg();
                }
                // Rotate the capture with the player so the ground lines up with the
                // spun dot field; fixed north in north-up mode.
                tick_terrain(px, py, pz, rotate ? yaw : 0.0);
                // NOTE: no capture-contents sweep here. Both directions were tried and both
                // failed: the HiddenActors/HiddenComponents BLACKLIST was silently ignored by
                // this capture (it hid 513 matbillboards + 86 billboards + 112 pals per cycle
                // and they all still rendered), and the ShowOnly WHITELIST blacked out the
                // ocean + structures. The boxes are fixed at the source instead, by capturing
                // lit (FinalColorLDR) rather than BaseColor. Dropping the sweep also removes a
                // per-2.4s FindAllOf storm that had pushed the minimap tick to ~48 ms.
            }
            else if (m_terrain_actor && on_game_thread)
            {
                // Terrain was toggled off but the capture actor is still parked -- it
                // keeps rendering every frame (GPU cost) and is the most teardown-fragile
                // object we own. Destroy it now: player_pose above just confirmed the
                // world is alive, so K2_DestroyActor is safe here (a real world teardown
                // takes the invalidate_world_caches path instead, which never calls it).
                // Only if it is still the actor we spawned; a collected one is just dropped.
                if (slot_live(m_terrain_actor, m_terrain_actor_idx))
                {
                    struct
                    {
                    } noargs;
                    Engine::call(m_terrain_actor, L"K2_DestroyActor", noargs);
                    Output::send<LogLevel::Default>(STR("[Lodestone] terrain: capture actor destroyed (toggled off)\n"));
                }
                drop_terrain();
            }

            // "You" marker: upgrade the gold dot to the vanilla player arrow once icons
            // load. Rotate mode keeps it pointing up (you always face up); north-up it
            // rotates to your facing (90 - yaw, verified in-game).
            if (m_minimap_you)
            {
                bool just_arrowed = false;
                if (!m_you_arrowed && m_icons_ready.load(std::memory_order_acquire))
                {
                    if (UObject* tex = layer_texture(L"T_icon_map_player"))
                    {
                        Engine::ParamsSetBrushFromTexture b{tex, false};
                        Engine::call(m_minimap_you, L"SetBrushFromTexture", b);
                        Style::make_image(m_minimap_you, 22.0);
                        Engine::ParamsSetColorAndOpacity w{{1.0f, 1.0f, 1.0f, 1.0f}};
                        Engine::call(m_minimap_you, L"SetColorAndOpacity", w);
                        m_you_arrowed = true;
                        just_arrowed = true;
                    }
                }
                // Only re-rotate when the facing actually changed (or the arrow was just
                // applied) -- skip the Slate invalidation while idle.
                if (has_yaw && (!idle || just_arrowed))
                {
                    const float ang = rotate ? 0.0f : static_cast<float>(90.0 - yaw);
                    Engine::ParamsSetRenderTransformAngle a{ang};
                    Engine::call(m_minimap_you, L"SetRenderTransformAngle", a);
                }
            }

            if (idle)
            {
                return;   // standing still: skip the dot relayout entirely
            }
            m_mm_last_px = px;
            m_mm_last_py = py;
            if (has_yaw)
            {
                m_mm_last_yaw = yaw;
            }
            m_mm_have_last = true;

            // The dot relayout is the expensive part (walks every on-layer's points) --
            // throttle it; the smooth bits above already ran.
            const auto now = std::chrono::steady_clock::now();
            if (now < m_next_minimap)
            {
                return;
            }
            m_next_minimap = now + std::chrono::milliseconds(100);
            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            if (!image_class)
            {
                return;
            }
            const double half = g_minimap_px / 2.0;
            const double eff_range = effective_range_uu();   // base * auto-zoom
            const double scale = half / eff_range;
            const bool icons = m_icons_ready.load(std::memory_order_acquire);
            // Rotate mode places each dot at the SAME camera-relative bearing the compass
            // strip uses (straight ahead = screen up), so the two surfaces always agree.
            // The old code rotated the world offset by (90 + yaw) -- a pure ROTATION -- but
            // the compass proved the world<->yaw frame also needs an EAST MIRROR
            // (CompassFlipEast) on top of the 180 reference (CompassYawOffset): without it a
            // node that is really BEHIND you reads as ahead -- Kenny: "look at the chest and
            // walk backwards to reach it", a clean 180. A rotation matrix cannot express a
            // reflection, so mirror via the bearing instead, reusing the compass's own tuned
            // constants so one settings edit keeps both surfaces aligned.
            const double DEG = 3.14159265358979323846 / 180.0;
            const double cam_b = (90.0 + yaw + g_compass_yaw_offset) * DEG;   // == compass cam_bearing

            size_t cursor = 0;
            bool focus_turn = !m_focus.on;   // focused: only the calls at the end draw
            auto place = [&](double wx, double wy, const wchar_t* icon, const Engine::FLinearColor_& col) {
                if (!focus_turn)
                {
                    return;
                }
                const double wdx = wx - px, wdy = wy - py;   // world offset (east, north)
                double sox, soy;                             // screen offset from centre (right, up+)
                if (rotate)
                {
                    // Bearing to the node in the compass's frame (flip_east mirrors left/
                    // right), minus the camera bearing -> angle clockwise from screen-up.
                    const double ex = g_compass_flip_east ? (px - wx) : (wx - px);
                    const double rel = std::atan2(ex, wdy) - cam_b;
                    const double r = std::hypot(wdx, wdy);
                    sox = r * std::sin(rel);
                    soy = r * std::cos(rel);
                }
                else
                {
                    sox = wdx;   // north-up: world east = screen right, north = up
                    soy = wdy;
                }
                if (sox < -eff_range || sox > eff_range || soy < -eff_range ||
                    soy > eff_range || cursor >= kMinimapMaxDots)
                {
                    return;
                }
                const float sx = static_cast<float>(half + sox * scale);
                const float sy = static_cast<float>(half - soy * scale);   // screen +y is down
                if (cursor >= m_minimap_dots.size())
                {
                    // Backing disc first, so it sits under its dot in the canvas's paint order.
                    UObject* back = nullptr;
                    UObject* back_slot = nullptr;
                    {
                        FStaticConstructObjectParameters bp{image_class, m_minimap_canvas};
                        back = UObjectGlobals::StaticConstructObject(bp);
                        Engine::ParamsAddChildToCanvas ba{back, nullptr};
                        if (!back || !Engine::call(m_minimap_canvas, L"AddChildToCanvas", ba) || !ba.ReturnValue)
                        {
                            return;
                        }
                        back_slot = ba.ReturnValue;
                        Engine::ParamsSetAnchors an{0, 0, 0, 0};
                        Engine::call(back_slot, L"SetAnchors", an);
                        Engine::ParamsSetAlignment al{{0.5, 0.5}};
                        Engine::call(back_slot, L"SetAlignment", al);
                        Style::make_round(back, kMinimapBackPx / 2.0);
                        Engine::ParamsSetColorAndOpacity bc{{0.02f, 0.03f, 0.05f, 0.72f}};
                        Engine::call(back, L"SetColorAndOpacity", bc);
                    }
                    FStaticConstructObjectParameters params{image_class, m_minimap_canvas};
                    UObject* d = UObjectGlobals::StaticConstructObject(params);
                    if (!d)
                    {
                        return;
                    }
                    Engine::ParamsAddChildToCanvas a{d, nullptr};
                    if (!Engine::call(m_minimap_canvas, L"AddChildToCanvas", a) || !a.ReturnValue)
                    {
                        return;
                    }
                    Engine::ParamsSetAnchors an{0, 0, 0, 0};
                    Engine::call(a.ReturnValue, L"SetAnchors", an);
                    Engine::ParamsSetAlignment al{{0.5, 0.5}};
                    Engine::call(a.ReturnValue, L"SetAlignment", al);
                    m_minimap_dots.push_back(d);
                    m_minimap_dot_slots.push_back(a.ReturnValue);
                    m_minimap_backs.push_back(back);
                    m_minimap_back_slots.push_back(back_slot);
                    // Not nullptr: that means "styled as a plain dot". A fresh UImage
                    // paints as a white square until styled, and an icon-less layer
                    // (lucky) asks for nullptr -- which used to match and skip the styling.
                    m_minimap_dot_icon.push_back(kUnstyledIcon);
                    m_minimap_dot_col.push_back(Engine::FLinearColor_{});
                }
                UObject* dot = m_minimap_dots[cursor];
                // Only touch the brush when this pooled slot changes what it shows:
                // pooled dots are reused across layers each update but rarely change,
                // and SetBrushFromTexture per dot per tick would be the expensive part.
                if (m_minimap_dot_icon[cursor] != icon || !same_color(m_minimap_dot_col[cursor], col))
                {
                    UObject* tex = (icons && icon) ? layer_texture(icon) : nullptr;
                    if (tex)
                    {
                        Engine::ParamsSetBrushFromTexture b{tex, false};
                        Engine::call(dot, L"SetBrushFromTexture", b);
                        Style::make_image(dot, kMinimapDotPx);
                        // The compass/map POI family (T_icon_compass_*, T_icon_map_*) is
                        // vanilla's own FRAMED art (the blue diamond chest etc.) -- render it
                        // full-colour so the frame reads crisply against the now-bright terrain,
                        // like PalMiniMap. Flattening it to a single-colour silhouette (the glyph
                        // tint) washed it out (Kenny: "icons disappeared" once the day map got
                        // bright). Item/ore glyphs still tint with the layer colour.
                        // Only art that carries its own colours goes untinted (icon_is_framed);
                        // the flat white compass glyphs (dungeon, boss, chest, junk) used to be
                        // swept in by a T_icon_compass_ prefix test and drew as white blobs.
                        const bool framed = Style::icon_is_framed(icon);
                        Engine::ParamsSetColorAndOpacity c{
                            (Style::icon_is_glyph(icon) && !framed) ? col
                                                                    : Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}};
                        Engine::call(dot, L"SetColorAndOpacity", c);
                    }
                    else
                    {
                        // Plain coloured dot (no icon for this layer, or icons not ready
                        // yet). Drop any texture a previous use left on the brush first.
                        Engine::ParamsSetBrushResourceObject none{nullptr};
                        Engine::call(dot, L"SetBrushResourceObject", none);
                        Style::make_round(dot, kMinimapDotPx / 2.0);
                        Engine::ParamsSetColorAndOpacity c{col};
                        Engine::call(dot, L"SetColorAndOpacity", c);
                    }
                    m_minimap_dot_icon[cursor] = tex ? icon : nullptr;
                    m_minimap_dot_col[cursor] = col;
                }
                Engine::ParamsSetOffsets o{sx, sy, static_cast<float>(kMinimapDotPx),
                                           static_cast<float>(kMinimapDotPx)};
                Engine::call(m_minimap_dot_slots[cursor], L"SetOffsets", o);
                Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                Engine::call(dot, L"SetVisibility", v);
                {
                    // Icon dots get the dark disc; a plain colour dot is its own marker.
                    const bool has_icon = m_minimap_dot_icon[cursor] != nullptr;
                    Engine::ParamsSetOffsets bo{sx, sy, static_cast<float>(kMinimapBackPx),
                                                static_cast<float>(kMinimapBackPx)};
                    Engine::call(m_minimap_back_slots[cursor], L"SetOffsets", bo);
                    Engine::ParamsSetVisibility bv{has_icon ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                    Engine::call(m_minimap_backs[cursor], L"SetVisibility", bv);
                }
                ++cursor;
            };
            int li = 0;
            for (const auto& layer : Data::kLayers)
            {
                const int id = li++;
                if (!is_layer_on(id))
                {
                    continue;
                }
                const Engine::FLinearColor_ col{Style::srgb8(layer.r), Style::srgb8(layer.g),
                                                Style::srgb8(layer.b), 1.0f};
                for (size_t i = 0; i < layer.count; ++i)
                {
                    if (!WorldItems::reachable(Data::kLayerZ[id].z[i], pz) || chest_gone(id, i))
                    {
                        continue;   // inside a dungeon the player is not in, or a looted chest
                    }
                    place(static_cast<double>(layer.points[i].x), static_cast<double>(layer.points[i].y),
                          layer.icon, col);
                }
            }
            // Collectable + live layers (effigies/notes/eggs/dungeons/fast-travel/tower/
            // sealed/lucky) are NOT in kLayers -- they live in the map dot pool (id >= 1000).
            // Draw them from m_dots so the minimap mirrors the big map: collected-aware
            // (base_hidden) and relic-type filtered (the pool was emitted under g_track_relic).
            // Populated after the first map open (like the compass); the static kLayers above
            // already show pre-open. Same per-tick walk cost class as compute_nearest.
            const size_t pooled = std::min(m_emit_cursor, m_dots.size());
            for (size_t i = 0; i < pooled; ++i)
            {
                const Dot& d = m_dots[i];
                if (d.layer_id < 1000 || d.base_hidden || d.backing || !is_layer_on(d.layer_id))
                {
                    continue;   // backing: a note's pin disc; the minimap's dark disc replaces it
                }
                if (d.layer_id == kPalSpeciesLayer && m_track_kind != TrackSpawn)
                {
                    continue;   // a real one is known: drawn below instead of the spawn points
                }
                // Eggs/dungeons/lucky spawn/despawn/stream as you walk, so their POOL
                // entry (a map-open snapshot) goes stale on the minimap exactly as it did
                // on the compass. Skip the stale copy -- drawn LIVE from m_live_nearest
                // just below, matching the compass's live injection.
                if (d.layer_id == kEggLayer || d.layer_id == kDungeonLayer || d.layer_id == kBossDungeonLayer ||
                    d.layer_id == kSchematicLayer || d.layer_id == kLuckyLayer)
                {
                    continue;
                }
                place(static_cast<double>(d.wx), static_cast<double>(d.wy), d.icon, Style::srgbf(d.color));
            }
            // Live actor layers: the nearest egg/dungeon/lucky from refresh_live_nearest's
            // own scan (independent of the map-open pool), so the minimap tracks them as
            // they move -- the same source the compass injects. Nearest-only (that is what
            // the live scan keeps); works even before the first map open.
            auto place_live = [&](int layer, const wchar_t* icon, const Engine::FLinearColor_& color) {
                if (!is_layer_on(layer))
                {
                    return;
                }
                auto it = m_live_nearest.find(layer);
                if (it != m_live_nearest.end() && it->second.valid)
                {
                    place(static_cast<double>(it->second.wx), static_cast<double>(it->second.wy), icon,
                          Style::srgbf(color));
                }
            };
            // Eggs carry the egg item art, same as on the big map, so they read as eggs.
            place_live(kEggLayer, Data::kEggIcon, Engine::FLinearColor_{1.0f, 0.82f, 0.15f, 1.0f});
            place_live(kDungeonLayer, kDungeonIcon, kDungeonColor);
            place_live(kBossDungeonLayer, kBossDungeonIcon, kBossDungeonColor);
            place_live(kSchematicLayer, kSchematicIcon, kSchematicColor);
            place_live(kLuckyLayer, kLuckyIcon, kLuckyColor);
            place_live(kCatchLayer, kCatchIcon, kCatchColor);
            if (m_focus.on)
            {
                focus_turn = true;
                const FocusAim aim = focus_aim();
                place(aim.x, aim.y, aim.way_in ? kWaypointIcon : m_focus.icon,
                      Style::srgbf(aim.way_in ? kWaypointColor : m_focus.color));
                if (focus_allows_catch())
                {
                    place_live(kCatchLayer, kCatchIcon, kCatchColor);
                }
            }
            if (m_track_kind != TrackSpawn && focus_allows_tracked())
            {
                place_live(kPalSpeciesLayer, track_pal_icon(), kPalColor);
            }
            // DIAG: is the vanishing a PLACEMENT problem (cursor==0) or a RENDER/visibility
            // one (cursor>0 but nothing on screen)? Log the placed count + the geometry so
            // one relaunch settles it.
            if (g_debug && now >= m_mm_dbg_at)
            {
                m_mm_dbg_at = now + std::chrono::seconds(3);
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] minimap dots: placed={} pool={} icons_ready={} rotate={} effR={:.0f}uu zoom={:.2f} half={:.0f}\n"),
                    cursor, m_minimap_dots.size(), icons ? 1 : 0, rotate ? 1 : 0, eff_range, m_auto_zoom, half);
                // Per-dot brush state. The leftover WHITE BLOCKS survived every terrain-capture
                // change (blacklist, whitelist, source swap), which means they are not in the
                // capture at all -- and their count matched `placed` exactly. So they are most
                // likely OUR dots drawn with an Image brush whose texture never resolved: a
                // white-tinted Image + no texture paints a blank white square, which is also
                // exactly what "the icons disappeared" looks like. Name each dot's icon and say
                // whether layer_texture() hands back a texture, so one relaunch settles it.
                for (size_t i = 0; i < cursor && i < 8; ++i)
                {
                    const wchar_t* ic = m_minimap_dot_icon[i];
                    Output::send<LogLevel::Default>(
                        STR("[Lodestone]   dot[{}] icon={} tex={}\n"), i, ic ? ic : STR("(none/colour-dot)"),
                        (ic && layer_texture(ic)) ? 1 : 0);
                }
            }
            for (size_t i = cursor; i < m_minimap_dots.size(); ++i)
            {
                Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                Engine::call(m_minimap_dots[i], L"SetVisibility", v);
                Engine::call(m_minimap_backs[i], L"SetVisibility", v);
            }
        }

        // Build the compass strip once on the HUD root (mirrors build_minimap): a dark
        // backing bar + a centre "ahead" tick. Markers are added lazily by
        // tick_compass_strip. Lifetime is keyed on the HUD root name, so a rebuilt HUD
        // (respawn/reload) rebuilds the strip instead of orphaning it.
        auto build_compass() -> void
        {
            // HUD rebuilt out from under us (map close / fast-travel / world stream)? Our
            // canvas + markers were children of the dead WBP_PlayerUI; a reflected write
            // into their reused memory does not fault, so no SEH can catch it -- it
            // silently corrupts and crashes later. Detect via the object-array slot (never
            // derefs the freed pointer) and drop the caches; the rebuild below re-attaches.
            if (m_compass_canvas && !slot_live(m_compass_canvas, m_compass_canvas_idx))
            {
                drop_compass_caches();
            }
            if (!g_compass)
            {
                if (m_compass_canvas)   // toggled off (F7): hide, keep widgets for re-show
                {
                    Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                    Engine::call(m_compass_canvas, L"SetVisibility", v);
                }
                return;
            }
            const auto now = std::chrono::steady_clock::now();
            if (m_compass_canvas)
            {
                // Re-show every call (cheap) so F7 off->on restores the strip IMMEDIATELY --
                // the toggle-off above collapsed it, and the scan throttle below used to
                // early-return before the re-show, hiding it for up to 5 s (Kenny).
                Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                Engine::call(m_compass_canvas, L"SetVisibility", v);
            }
            if (m_compass_canvas && now < m_next_compass_scan)
            {
                return;   // built; only re-scan the HUD at ~0.2 Hz to catch a rebuild
            }
            m_next_compass_scan = now + std::chrono::milliseconds(5000);
            UObject* root = hud_root();   // shared throttled walk (minimap reuses it)
            if (!root)
            {
                return;
            }
            const std::wstring root_name = root->GetFullName();
            if (m_compass_canvas)
            {
                if (m_compass_root_name == root_name)
                {
                    Engine::ParamsSetVisibility v{Engine::Vis_HitTestInvisible};
                    Engine::call(m_compass_canvas, L"SetVisibility", v);
                    return;
                }
                drop_compass_caches();   // HUD rebuilt; old canvas + pooled markers died with it
            }
            auto* canvas_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.CanvasPanel"));
            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            if (!canvas_class || !image_class)
            {
                return;
            }
            sweep_stale_hud_canvas(root, L"Lodestone_Compass");   // same reused-HUD leak as the minimap
            {
                FStaticConstructObjectParameters params{canvas_class, root};
                params.Name = FName(STR("Lodestone_Compass"));
                m_compass_canvas = UObjectGlobals::StaticConstructObject(params);
            }
            if (!m_compass_canvas)
            {
                return;
            }
            Engine::ParamsAddChildToCanvas add{m_compass_canvas, nullptr};
            if (!Engine::call(root, L"AddChildToCanvas", add) || !add.ReturnValue)
            {
                m_compass_canvas = nullptr;
                return;
            }
            UObject* slot = add.ReturnValue;
            m_compass_canvas_idx = m_compass_canvas->GetInternalIndex();   // capture live slot for slot_live()
            const double ax = g_compass_ax, ay = g_compass_ay;
            const float ox = (ax == 0.0) ? static_cast<float>(g_compass_ox)
                             : (ax == 1.0) ? static_cast<float>(-g_compass_ox) : 0.0f;
            const float oy = (ay == 0.0) ? static_cast<float>(g_compass_oy)
                             : (ay == 1.0) ? static_cast<float>(-g_compass_oy) : 0.0f;
            Engine::ParamsSetAnchors anch{ax, ay, ax, ay};
            Engine::call(slot, L"SetAnchors", anch);
            Engine::ParamsSetAlignment align{{ax, ay}};
            Engine::call(slot, L"SetAlignment", align);
            Engine::ParamsSetOffsets offs{ox, oy, static_cast<float>(g_compass_w),
                                          static_cast<float>(g_compass_h)};
            Engine::call(slot, L"SetOffsets", offs);
            Engine::ParamsSetZOrder z{50};
            Engine::call(slot, L"SetZOrder", z);

            auto add_child = [&](UObject* w) -> UObject* {
                Engine::ParamsAddChildToCanvas a{w, nullptr};
                return (Engine::call(m_compass_canvas, L"AddChildToCanvas", a) && a.ReturnValue) ? a.ReturnValue
                                                                                                : nullptr;
            };
            // Dark backing bar so the item icons read against the bright world behind.
            {
                FStaticConstructObjectParameters params{image_class, m_compass_canvas};
                if (UObject* bg = UObjectGlobals::StaticConstructObject(params))
                {
                    Style::make_round(bg, 8.0);
                    Engine::ParamsSetColorAndOpacity c{{0.04f, 0.05f, 0.07f, 0.55f}};
                    Engine::call(bg, L"SetColorAndOpacity", c);
                    Engine::ParamsSetVisibility sv{Engine::Vis_HitTestInvisible};
                    Engine::call(bg, L"SetVisibility", sv);
                    if (UObject* bslot = add_child(bg))
                    {
                        Engine::ParamsSetAnchors fa{0, 0, 1, 1};   // stretch: offsets = margins
                        Engine::call(bslot, L"SetAnchors", fa);
                        Engine::ParamsSetOffsets fo{0.0f, 0.0f, 0.0f, 0.0f};
                        Engine::call(bslot, L"SetOffsets", fo);
                    }
                    m_compass_backing = bg;
                }
            }
            // Centre tick: a thin gold vertical bar marking "straight ahead".
            {
                FStaticConstructObjectParameters params{image_class, m_compass_canvas};
                if (UObject* tick = UObjectGlobals::StaticConstructObject(params))
                {
                    Style::make_round(tick, 1.0);
                    Engine::ParamsSetColorAndOpacity c{{Style::kAccentR, Style::kAccentG, Style::kAccentB, 0.9f}};
                    Engine::call(tick, L"SetColorAndOpacity", c);
                    Engine::ParamsSetVisibility sv{Engine::Vis_HitTestInvisible};
                    Engine::call(tick, L"SetVisibility", sv);
                    if (UObject* tslot = add_child(tick))
                    {
                        Engine::ParamsSetAnchors ca{0.5, 0.5, 0.5, 0.5};
                        Engine::call(tslot, L"SetAnchors", ca);
                        Engine::ParamsSetAlignment cal{{0.5, 0.5}};
                        Engine::call(tslot, L"SetAlignment", cal);
                        Engine::ParamsSetOffsets co{0.0f, 0.0f, 2.0f, static_cast<float>(g_compass_h - 10.0)};
                        Engine::call(tslot, L"SetOffsets", co);
                    }
                    m_compass_center = tick;
                }
            }
            m_compass_root_name = root_name;
            // Log every (re)build, not just the first -- mirrors the minimap, and is how we
            // confirm the strip re-attaches to a server's rebuilt HUD (it only reaches here on
            // a fresh construct, so this is not per-frame spam).
            Output::send<LogLevel::Default>(STR("[Lodestone] compass strip built on {}\n"), root_name);
        }

        // Place the nearest uncollected node of each enabled layer on the strip at its
        // CAMERA-relative bearing. No object-array walk: player_pose uses the cached PC,
        // and the nearest set is the pre-computed m_nearest (refreshed at ~1 Hz here).
        auto tick_compass_strip() -> void
        {
            if (!g_compass)
            {
                return;
            }
            // Rate-limited "why is the strip empty" probe. The strip going silent
            // mid-session was the tick early-returning; this says which gate.
            auto dbg_gate = [this](const wchar_t* why) {
                if (!g_debug)
                {
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now >= m_next_compass_dbg)
                {
                    m_next_compass_dbg = now + std::chrono::milliseconds(3000);
                    Output::send<LogLevel::Default>(STR("[Lodestone] compass idle: {}\n"), why);
                }
            };
            if (!m_compass_canvas)
            {
                dbg_gate(L"no canvas (HUD not found/orphaned -- build_compass could not attach)");
                return;
            }
            if (!slot_live(m_compass_canvas, m_compass_canvas_idx))
            {
                drop_compass_caches();   // HUD died since build_compass; next build re-attaches
                return;
            }
            double px = 0, py = 0, pz = 0, yaw = 0;
            bool has_yaw = false;
            if (!player_pose(px, py, pz, yaw, has_yaw) || !has_yaw)
            {
                dbg_gate(L"no camera yaw (player_pose/GetControlRotation failed)");
                return;   // no camera heading -> can't place camera-relative; hold
            }
            const auto now = std::chrono::steady_clock::now();
            // Refresh the nearest-per-layer set at ~1 Hz (a ~7.6k-dot pass). It needs the
            // map opened once so m_dots/m_calibration exist; until then m_nearest is
            // empty and the strip shows just its frame.
            if (now >= m_next_compass_recompute)
            {
                m_next_compass_recompute = now + std::chrono::milliseconds(1000);
                compute_nearest(px, py, pz);
                // Overlay the LIVE actor layers (eggs/dungeons/lucky). compute_nearest just
                // rebuilt m_nearest from the map-open pool, which is stale for things that spawn/
                // stream while walking -- refresh_live_nearest keeps m_live_nearest fresh off its
                // own scan, so inject each here. A layer with no scanned entry yet is LEFT as the
                // pool value (avoids a brief vanish before its first round-robin scan).
                struct LiveMeta
                {
                    int layer;
                    const wchar_t* icon;
                    Engine::FLinearColor_ color;
                };
                static const LiveMeta kLiveMeta[] = {
                    {kEggLayer, Data::kEggIcon, {1.0f, 0.82f, 0.15f, 1.0f}},
                    {kDungeonLayer, kDungeonIcon, kDungeonColor},
                    {kBossDungeonLayer, kBossDungeonIcon, kBossDungeonColor},
                    {kSchematicLayer, kSchematicIcon, kSchematicColor},
                    {kLuckyLayer, kLuckyIcon, kLuckyColor},
                    {kCatchLayer, kCatchIcon, kCatchColor},
                };
                for (const auto& lm : kLiveMeta)
                {
                    auto it = m_live_nearest.find(lm.layer);
                    if (it == m_live_nearest.end())
                    {
                        continue;   // not scanned yet: keep whatever compute_nearest set
                    }
                    if (it->second.valid && is_layer_on(lm.layer))
                    {
                        m_nearest[lm.layer] = Nearest{it->second.dist, 0.0, it->second.wx, it->second.wy, lm.icon,
                                                      lm.color, it->second.wz, it->second.has_z};
                    }
                    else
                    {
                        m_nearest.erase(lm.layer);
                    }
                }
                // Tracked Pal: the live tracker's pick (a real one, else the nearest spawn
                // point not yet checked) replaces the map-open pool's nearest dot.
                overlay_tracked_pal(px, py);
            }
            // The focus: not on the 1 Hz clock, so a Pal's marker moves with the Pal.
            if (m_focus.on)
            {
                const FocusAim aim = focus_aim();
                m_nearest[kWaypointLayer] = Nearest{std::hypot(aim.x - px, aim.y - py), 0.0, aim.x, aim.y,
                                                    aim.way_in ? kWaypointIcon : m_focus.icon,
                                                    aim.way_in ? kWaypointColor : m_focus.color, aim.z, aim.has_z};
            }
            else
            {
                m_nearest.erase(kWaypointLayer);
            }
            // NO idle-skip (2026-07-20). It used to early-return here when the player had not
            // moved -- but that STRANDED markers collapsed: once a transient placed=0 (map
            // close / dots cleared / icons not ready at first place) hid them via the
            // collapse-unused loop below, standing still kept them hidden forever ("dark bar,
            // no icons", Kenny). The expensive part -- compute_nearest -- is already throttled
            // to 1 Hz above; the place loop below is a handful of SetOffsets, cheap enough to
            // run every tick so the markers always reflect the current nearest set.

            auto* image_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.Image"));
            auto* txt_class =
                UObjectGlobals::StaticFindObject<UClass*>(nullptr, nullptr, STR("/Script/UMG.TextBlock"));
            if (!image_class || !txt_class)
            {
                return;
            }
            const double half = g_compass_w / 2.0;
            const double arc = std::max(10.0, g_compass_arc);
            const double kpx = half / arc;   // px per degree across the shown arc
            const bool icons = m_icons_ready.load(std::memory_order_acquire);
            const double isz = std::clamp(g_compass_h * 0.5, 16.0, 28.0);
            // Camera forward bearing (clockwise from north), matching the target bearings
            // wb = atan2(dx=east, dy=north). The game's yaw increases CLOCKWISE (turn right
            // = +yaw), so 90+yaw gets the turn RESPONSE right (d(rel)/d(yaw) = 1). The
            // absolute reference is the flaky part: the +180 that used to live here was never
            // validated in-game (the compass never showed on a server until 2026-07-20), and
            // once it did, walking to a centred marker moved you AWAY -- i.e. +180 was one
            // half-turn too far. Playtest chain: 90+yaw+180 = "farther away" (180 off);
            // 90+yaw (offset 0, flip off) = "NE shows NW" (left/right MIRROR -> CompassFlipEast);
            // 90+yaw flip-on offset 0 = "north shows south" (clean 180) -> offset 180. So the
            // shipped defaults are CompassFlipEast=on + CompassYawOffset=180, both runtime-
            // tunable so any residual is a settings edit, not a rebuild (mouse-look can't be
            // scripted).
            const double cam_bearing = 90.0 + yaw + g_compass_yaw_offset;

            // Where a marker sits: on the arc, parked past the strip's left/right end, or in
            // the row under it for things behind you (CompassEdges).
            enum Zone : uint8_t
            {
                ZoneArc,
                ZoneLeft,
                ZoneRight,
                ZoneBehind,
            };
            struct Place
            {
                double x;
                double dist;
                const wchar_t* icon;
                Engine::FLinearColor_ color;
                int layer;
                Zone zone = ZoneArc;
                double rel = 0.0;       // camera-relative bearing, orders the off-arc rows
                double y = -7.0;        // icon centre, from the strip's vertical centre
                double label_y = 11.0;  // distance text centre
                bool skip = false;      // over its zone's cap
            };
            std::vector<Place> places;
            int enabled_seen = 0, arc_culled = 0;   // dev: why the strip is empty
            const bool edges = g_compass_edges && arc < 180.0;
            const double back = std::clamp(g_compass_behind_arc, 0.0, 90.0);
            // Build the per-marker debug text only on the frame that will print it --
            // it used to be formatted for every marker every frame and thrown away.
            const bool dbg_due = g_debug && now >= m_next_compass_dbg;
            std::wstring dbg;
            for (const auto& [layer_id, n] : m_nearest)
            {
                if (!hud_shows(layer_id))
                {
                    continue;
                }
                ++enabled_seen;
                // Flip the east delta to mirror left/right (CompassFlipEast) -- see the global.
                const double dx = g_compass_flip_east ? (px - n.wx) : (n.wx - px);
                double wb = std::atan2(dx, n.wy - py) * 180.0 / 3.14159265358979323846;
                double rel = wb - cam_bearing;
                while (rel > 180.0)
                {
                    rel -= 360.0;
                }
                while (rel < -180.0)
                {
                    rel += 360.0;
                }
                if (dbg_due && dbg.size() < 400)
                {
                    // wb0 = the marker's TRUE world compass bearing (0=N,90=E,180=S,270=W),
                    // unflipped, camera-independent. With yaw + rel below, naming one marker's
                    // real direction pins the whole convention (calibration, not per-frame use).
                    double wb0 = std::atan2(n.wx - px, n.wy - py) * 180.0 / 3.14159265358979323846;
                    if (wb0 < 0) wb0 += 360.0;
                    wchar_t b[96];
                    swprintf(b, 96, L"%ls(wb=%.0f rel=%.0f d=%.0f) ", layer_key(layer_id), wb0, rel, n.dist_uu);
                    dbg += b;
                }
                Zone zone = ZoneArc;
                if (rel < -arc || rel > arc)
                {
                    ++arc_culled;
                    if (!edges)
                    {
                        continue;   // behind you / outside the shown arc
                    }
                    zone = (std::abs(rel) >= 180.0 - back) ? ZoneBehind : (rel < 0.0 ? ZoneLeft : ZoneRight);
                }
                places.push_back({half + rel * kpx, n.dist_uu, n.icon, n.color, layer_id, zone, rel});
            }
            // Nearest last, so a closer marker draws over a farther one at the same spot.
            std::sort(places.begin(), places.end(),
                      [](const Place& a, const Place& b) { return a.dist > b.dist; });

            // Lay out the off-arc zones. Order still means direction: each side row runs
            // outward from the bar in the order you would turn to face it, and the behind
            // row reads like a rear-view mirror (behind-left on the left). Too many in one
            // zone keeps the nearest few -- one row must not run across the screen.
            constexpr size_t kSideMax = 6, kBehindMax = 8;
            const double step = std::max(isz + 12.0, 36.0);
            const double edge_gap = 24.0;   // room for the chevron between the bar and the row
            const double margin = 6.0;      // keep clear of the screen edge
            std::vector<size_t> zl, zr, zb;
            for (size_t i = 0; i < places.size(); ++i)
            {
                switch (places[i].zone)
                {
                case ZoneLeft:
                    zl.push_back(i);
                    break;
                case ZoneRight:
                    zr.push_back(i);
                    break;
                case ZoneBehind:
                    zb.push_back(i);
                    break;
                default:
                    break;
                }
            }
            size_t capped = 0;
            auto cap = [&](std::vector<size_t>& z, size_t max) {
                if (z.size() <= max)
                {
                    return;
                }
                // Nearest first, but a real tracked Pal is never the one left out.
                auto real = [&](size_t i) { return places[i].layer == kPalSpeciesLayer && m_track_kind != TrackSpawn; };
                std::sort(z.begin(), z.end(), [&](size_t a, size_t b) {
                    return real(a) != real(b) ? real(a) : places[a].dist < places[b].dist;
                });
                for (size_t i = max; i < z.size(); ++i)
                {
                    places[z[i]].skip = true;
                    ++capped;
                }
                z.resize(max);
            };
            auto by_turn = [&](size_t a, size_t b) { return std::abs(places[a].rel) < std::abs(places[b].rel); };

            // Room around the strip, from its anchor/offset and the screen size (refreshed
            // every 2 s). Unknown screen size = unlimited room = the old placement.
            if (edges)
            {
                refresh_viewport(now);
            }
            const double kHuge = 1e9;
            double room_l = kHuge, room_r = kHuge, room_below = kHuge, room_above = kHuge;
            if (m_vp_w > 0.0 && m_vp_h > 0.0)
            {
                const double sl = g_compass_ax == 0.0   ? g_compass_ox
                                  : g_compass_ax == 1.0 ? m_vp_w - g_compass_ox - g_compass_w
                                                        : (m_vp_w - g_compass_w) / 2.0;
                const double st = g_compass_ay == 0.0   ? g_compass_oy
                                  : g_compass_ay == 1.0 ? m_vp_h - g_compass_oy - g_compass_h
                                                        : (m_vp_h - g_compass_h) / 2.0;
                room_l = sl;
                room_r = m_vp_w - sl - g_compass_w;
                room_above = st;
                room_below = m_vp_h - st - g_compass_h;
            }
            // How many markers fit in a row running outward from a strip end.
            auto fit_out = [&](double room) -> size_t {
                const double need = edge_gap + isz + margin;
                return room < need ? 0 : static_cast<size_t>((room - need) / step) + 1;
            };
            // The row under the strip (behind markers, and a side that has no room outside).
            // Flipped ABOVE the strip when a bottom-anchored strip leaves no room below.
            const double under_need = 4.0 + isz + 18.0 + 8.0 + margin;   // icon + distance text
            const bool row_up = room_below < under_need && room_above >= under_need;
            const double row_y = row_up ? -(g_compass_h / 2.0 + 30.0) : g_compass_h / 2.0 + 4.0 + isz / 2.0;
            const double chev_y = -9.0;

            cap(zb, kBehindMax);
            std::sort(zb.begin(), zb.end(), [&](size_t a, size_t b) {
                auto mirror = [](double rel) { return rel < 0.0 ? -(180.0 + rel) : 180.0 - rel; };
                return mirror(places[a].rel) < mirror(places[b].rel);
            });
            const double row_left = half - (static_cast<double>(zb.size()) - 1.0) / 2.0 * step;
            // Space at each end of the under-row that the behind row leaves free.
            const double under_free = zb.empty() ? half : row_left - isz / 2.0 - 8.0;
            auto fit_under = [&]() -> size_t {
                return under_free < isz + 2.0 ? 0 : static_cast<size_t>((under_free - isz - 2.0) / step) + 1;
            };
            // A side goes outside if its whole (capped) row fits there, else folds onto the
            // under-row at its own end, running inward. Either way order = turn order.
            bool fold_l = false, fold_r = false;
            auto lay_side = [&](std::vector<size_t>& z, bool left, double room, bool& folded) {
                cap(z, kSideMax);
                std::sort(z.begin(), z.end(), by_turn);
                const size_t out = fit_out(room);
                if (z.size() <= out)
                {
                    for (size_t i = 0; i < z.size(); ++i)
                    {
                        const double d = edge_gap + isz / 2.0 + static_cast<double>(i) * step;
                        places[z[i]].x = left ? -d : g_compass_w + d;
                    }
                    return;
                }
                folded = true;
                // nearest-turn first, so a fold that cannot hold them all drops the far turns
                const size_t keep = std::min(z.size(), fit_under());
                for (size_t i = keep; i < z.size(); ++i)
                {
                    places[z[i]].skip = true;
                    ++capped;
                }
                z.resize(keep);
                for (size_t i = 0; i < z.size(); ++i)
                {
                    Place& pl = places[z[i]];
                    const double d = isz / 2.0 + 2.0 + static_cast<double>(i) * step;
                    pl.x = left ? d : g_compass_w - d;
                    pl.y = row_y;
                    pl.label_y = row_y + 18.0;
                }
            };
            lay_side(zl, true, room_l, fold_l);
            lay_side(zr, false, room_r, fold_r);
            for (size_t i = 0; i < zb.size(); ++i)
            {
                Place& p = places[zb[i]];
                p.x = row_left + static_cast<double>(i) * step;
                p.y = row_y;
                p.label_y = row_y + 18.0;
            }
            // Chevrons + caption: lazily made TextBlocks, shown only while their zone is used.
            // Each pushes offsets/visibility only when they change.
            auto chrome = [&](int which, UObject*& w, UObject*& slot, const wchar_t* text, double scale, float cx,
                              float cy, float width, bool show) {
                ChromeState& st = m_compass_chrome[which];
                if (!w && show && !st.failed)
                {
                    FStaticConstructObjectParameters params{txt_class, m_compass_canvas};
                    UObject* t = UObjectGlobals::StaticConstructObject(params);
                    Engine::ParamsAddChildToCanvas a{t, nullptr};
                    if (!t || !Engine::call(m_compass_canvas, L"AddChildToCanvas", a) || !a.ReturnValue)
                    {
                        st.failed = true;   // retried when the strip is rebuilt
                        return;
                    }
                    w = t;
                    slot = a.ReturnValue;
                    st = ChromeState{};
                    Engine::ParamsSetAnchors an{0, 0.5, 0, 0.5};
                    Engine::call(slot, L"SetAnchors", an);
                    Engine::ParamsSetAlignment al{{0.5, 0.5}};
                    Engine::call(slot, L"SetAlignment", al);
                    Engine::ParamsSetJustification j{1};   // centre in its slot
                    Engine::call(w, L"SetJustification", j);
                    Engine::ParamsSetTextColor tc{{Style::kAccentR, Style::kAccentG, Style::kAccentB, 0.95f}, 0};
                    Engine::call(w, L"SetColorAndOpacity", tc);
                    Engine::ParamsSetRenderScale rs{{scale, scale}};
                    Engine::call(w, L"SetRenderScale", rs);
                    Engine::ParamsSetText tx{FText(text)};
                    Engine::call(w, L"SetText", tx);
                    Engine::ParamsSetVisibility hv{Engine::Vis_Collapsed};
                    Engine::call(w, L"SetVisibility", hv);
                }
                if (!w)
                {
                    return;
                }
                if (show && (cx != st.x || cy != st.y))
                {
                    Engine::ParamsSetOffsets o{cx, cy, width, 30.0f};
                    Engine::call(slot, L"SetOffsets", o);
                    st.x = cx;
                    st.y = cy;
                }
                if (show != st.shown)
                {
                    Engine::ParamsSetVisibility v{show ? Engine::Vis_HitTestInvisible : Engine::Vis_Collapsed};
                    Engine::call(w, L"SetVisibility", v);
                    st.shown = show;
                }
            };
            // A folded side's chevron moves onto the under-row, just inside its strip end.
            chrome(0, m_compass_chev_l, m_compass_chev_l_slot, L"«", 0.8,
                   static_cast<float>(-edge_gap / 2.0),
                   static_cast<float>(fold_l ? row_y : chev_y), 30.0f, !zl.empty() && (!fold_l || room_l >= 20.0));
            chrome(1, m_compass_chev_r, m_compass_chev_r_slot, L"»", 0.8,
                   static_cast<float>(g_compass_w + edge_gap / 2.0), static_cast<float>(fold_r ? row_y : chev_y),
                   30.0f, !zr.empty() && (!fold_r || room_r >= 20.0));
            // "behind" caption: left of the behind row, or right of it if the left side folded
            // onto the same row (they would overlap).
            const double cap_x = fold_l ? row_left + (static_cast<double>(zb.size()) - 0.5) * step + 24.0
                                        : row_left - isz / 2.0 - 24.0;
            chrome(2, m_compass_behind_cap, m_compass_behind_cap_slot, L"behind", 0.5, static_cast<float>(cap_x),
                   static_cast<float>(row_y), 90.0f, !zb.empty());
            if (dbg_due)
            {
                m_next_compass_dbg = now + std::chrono::milliseconds(3000);
                // off-arc = outside CompassArc (culled only when CompassEdges=0); capped =
                // over a zone's limit or no room on screen, never drawn; drawn = on screen.
                const size_t drawn = places.size() - capped;
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] compass: nearest={} enabled={} drawn={} off-arc={} capped={} arc=±{:.0f} "
                        "edges L/R/behind={}/{}/{}{}{}{} screen={:.0f}x{:.0f} yaw={:.0f} | {}\n"),
                    m_nearest.size(), enabled_seen, drawn, arc_culled, capped, arc, zl.size(), zr.size(), zb.size(),
                    fold_l ? STR(" foldL") : STR(""), fold_r ? STR(" foldR") : STR(""),
                    row_up ? STR(" rowUp") : STR(""), m_vp_w, m_vp_h, yaw, dbg.c_str());
            }

            std::unordered_set<int> shown;
            for (const auto& p : places)
            {
                if (p.skip)
                {
                    continue;   // over its zone's cap: collapsed by the loop below
                }
                size_t idx = 0;
                auto ixit = m_compass_marker_ix.find(p.layer);
                if (ixit != m_compass_marker_ix.end())
                {
                    idx = ixit->second;
                }
                else
                {
                    CompassMarker m{};
                    {
                        FStaticConstructObjectParameters params{image_class, m_compass_canvas};
                        m.icon = UObjectGlobals::StaticConstructObject(params);
                        if (!m.icon)
                        {
                            continue;
                        }
                        Engine::ParamsAddChildToCanvas a{m.icon, nullptr};
                        if (!Engine::call(m_compass_canvas, L"AddChildToCanvas", a) || !a.ReturnValue)
                        {
                            continue;
                        }
                        m.icon_slot = a.ReturnValue;
                        Engine::ParamsSetAnchors an{0, 0.5, 0, 0.5};
                        Engine::call(m.icon_slot, L"SetAnchors", an);
                        Engine::ParamsSetAlignment al{{0.5, 0.5}};
                        Engine::call(m.icon_slot, L"SetAlignment", al);
                    }
                    {
                        FStaticConstructObjectParameters params{txt_class, m_compass_canvas};
                        m.label = UObjectGlobals::StaticConstructObject(params);
                        if (m.label)
                        {
                            Engine::ParamsAddChildToCanvas a{m.label, nullptr};
                            if (Engine::call(m_compass_canvas, L"AddChildToCanvas", a) && a.ReturnValue)
                            {
                                m.label_slot = a.ReturnValue;
                                Engine::ParamsSetAnchors an{0, 0.5, 0, 0.5};
                                Engine::call(m.label_slot, L"SetAnchors", an);
                                Engine::ParamsSetAlignment al{{0.5, 0.5}};
                                Engine::call(m.label_slot, L"SetAlignment", al);
                                // TextBlock.SetColorAndOpacity takes an FSlateColor, not a
                                // bare FLinearColor -- the missing ColorUseRule byte read
                                // stack garbage and flipped the text white<->black. Pass a
                                // full FSlateColor with rule 0 (UseColor_Specified).
                                Engine::ParamsSetTextColor tc{{1.0f, 1.0f, 1.0f, 0.95f}, 0};
                                Engine::call(m.label, L"SetColorAndOpacity", tc);
                                // Writing Font.Size directly did NOT resize an already-
                                // parented+measured label -- the text stayed ~24px and
                                // buried the icons (Kenny, twice). Shrink it reliably with a
                                // render-transform scale (same primitive the dots use) to
                                // roughly match vanilla's tiny compass distance.
                                Engine::ParamsSetRenderScale rsz{{0.45, 0.45}};
                                Engine::call(m.label, L"SetRenderScale", rsz);
                            }
                        }
                    }
                    idx = m_compass_markers.size();
                    m_compass_markers.push_back(m);
                    m_compass_marker_ix.emplace(p.layer, idx);
                }
                CompassMarker& m = m_compass_markers[idx];
                // Art: item icon (white tint) / a glyph tinted with the layer colour /
                // a plain coloured dot until icons load. Only re-brush on a change.
                const bool glyph = p.icon && Style::icon_is_glyph(p.icon);
                if (!m.styled || m.cur_icon != p.icon || m.cur_glyph != glyph || !same_color(m.cur_color, p.color))
                {
                    UObject* tex = (icons && p.icon) ? layer_texture(p.icon) : nullptr;
                    if (tex)
                    {
                        Engine::ParamsSetBrushFromTexture b{tex, false};
                        Engine::call(m.icon, L"SetBrushFromTexture", b);
                        Style::make_image(m.icon, isz);
                        Engine::ParamsSetColorAndOpacity c{
                            glyph ? p.color : Engine::FLinearColor_{1.0f, 1.0f, 1.0f, 1.0f}};
                        Engine::call(m.icon, L"SetColorAndOpacity", c);
                    }
                    else
                    {
                        // Plain coloured dot. Drop any texture a previous use left on the
                        // brush first, or the rounded box would be filled with it.
                        Engine::ParamsSetBrushResourceObject none{nullptr};
                        Engine::call(m.icon, L"SetBrushResourceObject", none);
                        Style::make_round(m.icon, isz / 2.0);
                        Engine::ParamsSetColorAndOpacity c{p.color};
                        Engine::call(m.icon, L"SetColorAndOpacity", c);
                    }
                    m.cur_icon = tex ? p.icon : nullptr;
                    m.cur_glyph = glyph;
                    m.cur_color = p.color;
                    m.styled = true;
                }
                // A real tracked Pal: bigger, pulsing, red distance. Last seen: orange.
                const int kind = p.layer == kPalSpeciesLayer ? static_cast<int>(m_track_kind) : -1;
                const double msz = kind == TrackLive         ? isz * (1.2 + 0.25 * pulse(now))
                                   : kind == TrackRemembered ? isz * 1.15
                                                             : isz;
                if (m.label && m.cur_kind != kind)
                {
                    Engine::ParamsSetTextColor tc{kind_color(kind, {1.0f, 1.0f, 1.0f, 0.95f}), 0};
                    Engine::call(m.label, L"SetColorAndOpacity", tc);
                    m.cur_kind = kind;
                }
                Engine::ParamsSetOffsets io{static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(msz),
                                            static_cast<float>(msz)};
                Engine::call(m.icon_slot, L"SetOffsets", io);
                // Off the arc reads as "not in view": dimmed, so it never passes for a target
                // you are facing. Only re-set on a change of zone.
                // A spot where the tracked Pal might spawn is dimmed too; a real one never is.
                const float opacity = kind == TrackLive ? 1.0f
                                                        : ((p.zone == ZoneArc) ? 1.0f : 0.7f) *
                                                              (kind == TrackSpawn ? 0.6f : 1.0f);
                if (m.cur_opacity != opacity)
                {
                    Engine::ParamsSetRenderOpacity ro{opacity};
                    Engine::call(m.icon, L"SetRenderOpacity", ro);
                    if (m.label)
                    {
                        Engine::call(m.label, L"SetRenderOpacity", ro);
                    }
                    m.cur_opacity = opacity;
                }
                Engine::ParamsSetVisibility iv{Engine::Vis_HitTestInvisible};
                Engine::call(m.icon, L"SetVisibility", iv);
                if (m.label && m.label_slot)
                {
                    const double meters = p.dist / 100.0;
                    wchar_t buf[24];
                    if (meters >= 1000.0)
                    {
                        std::swprintf(buf, std::size(buf), L"%.1fkm", meters / 1000.0);
                    }
                    else
                    {
                        std::swprintf(buf, std::size(buf), L"%.0fm", meters);
                    }
                    if (m.cur_text != buf)
                    {
                        Engine::ParamsSetText st{FText(buf)};
                        Engine::call(m.label, L"SetText", st);
                        m.cur_text = buf;
                    }
                    Engine::ParamsSetOffsets lo{static_cast<float>(p.x), static_cast<float>(p.label_y), 38.0f, 12.0f};
                    Engine::call(m.label_slot, L"SetOffsets", lo);
                    Engine::ParamsSetVisibility lv{Engine::Vis_HitTestInvisible};
                    Engine::call(m.label, L"SetVisibility", lv);
                }
                // Nearest draws on top: z-order by distance, since markers are no longer
                // created in distance order (each belongs to a fixed layer now).
                const int z = 1000 - static_cast<int>(std::min(999.0, p.dist / 100.0));
                Engine::ParamsSetZOrder zo{z};
                Engine::call(m.icon_slot, L"SetZOrder", zo);
                if (m.label_slot)
                {
                    Engine::call(m.label_slot, L"SetZOrder", zo);
                }
                shown.insert(p.layer);
            }
            // Collapse each layer whose marker is NOT shown this frame. A layer only ever
            // hides its OWN marker -- never reassigned to another layer -- so a marker can't
            // strand showing a stale effigy ("2 where 1") or flip icons as you turn.
            for (const auto& [layer, ix] : m_compass_marker_ix)
            {
                if (shown.count(layer))
                {
                    continue;
                }
                Engine::ParamsSetVisibility v{Engine::Vis_Collapsed};
                if (m_compass_markers[ix].icon)
                {
                    Engine::call(m_compass_markers[ix].icon, L"SetVisibility", v);
                }
                if (m_compass_markers[ix].label)
                {
                    Engine::call(m_compass_markers[ix].label, L"SetVisibility", v);
                }
            }
        }

        auto tick() -> void
        {
            PerfMax<std::atomic<long long>> perf{m_perf_tick_max_us};
            // Before find_map: the title screen has no map, so anything below the
            // early-out never runs there -- which is exactly where autoload lives.
            try_autoload();
            tick_map_guarded();
        }
        // The map/panel/dot work below touches UMG on the on_update thread. On a server
        // the game streams the map body in and out from under us; touching a freed widget
        // mid-teardown is an ACCESS VIOLATION (not a C++ throw) and crashed the game when
        // Kenny toggled a layer with the map open (pool bounded at 1401, so not the old
        // widget-count spike -- a teardown race). Guard it exactly like the per-frame
        // minimap driver (minimap_frame): an outer C++ catch for a ProcessEvent-not-
        // available throw during a transition, and an inner SEH that swallows the AV and
        // skips the frame. Split across functions -- MSVC forbids __try in a function that
        // also has C++ objects needing unwind (which tick_map is full of).
        auto tick_map_guarded() -> void
        {
            try
            {
                // Walks first, WITHOUT the state lock: they only read the object array and
                // publish through their own small lock (scan_live_candidates) or a local
                // (find_map). A 50-110 ms walk under the lock would make the game thread skip
                // HUD frames. The pointers they return are re-checked with slot_live once the
                // lock is held.
                MapFind found{};
                tick_walks_seh(found);
                publish_find(found);
                // The game thread owns every UMG write (map_frame). Drive the map from here
                // ONLY while that driver is silent -- the server EngineTick stall.
                const bool fallback = !map_frame_alive();
                if (fallback != m_map_fallback)
                {
                    m_map_fallback = fallback;
                    Output::send<LogLevel::Warning>(
                        fallback ? STR("[Lodestone] map: game-thread driver silent -- update thread drives the map\n")
                                 : STR("[Lodestone] map: game-thread driver back\n"));
                }
                if (!fallback)
                {
                    return;
                }
                std::lock_guard<std::mutex> state(m_state_mx);
                tick_map_seh(found);
            }
            catch (...)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] tick_map: C++ throw caught (frame skipped)\n"));
            }
            // Report a caught AV from the C++ layer (the __except scope stays object-free).
            if (m_seh_new.exchange(false))
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] tick_map: SEH caught AV #{} (frame skipped)\n"),
                                                m_seh_hits.load());
            }
        }
        // Game-thread map driver: runs tick_map on the latest walk the update thread
        // published (~every 300 ms). Called from the EngineTick hook after minimap_frame.
        auto map_frame() -> void
        {
            const auto now = std::chrono::steady_clock::now();
            m_last_map_frame.store(now.time_since_epoch().count(), std::memory_order_relaxed);
            MapFind found{};
            uint64_t seq = 0;
            {
                // try-lock only (see on_constructed): a busy slot = try next frame.
                std::unique_lock<std::mutex> lock(m_find_mx, std::try_to_lock);
                if (!lock.owns_lock())
                {
                    return;
                }
                // A fresh publish, or 400 ms without one (keep polling panel clicks).
                if (m_pub_seq == 0 || (m_pub_seq == m_map_frame_seq && now < m_next_map_frame))
                {
                    return;
                }
                found = m_pub_find;
                seq = m_pub_seq;
            }
            // Never block the game: if the update thread holds the state (fallback driver)
            // try again next frame.
            std::unique_lock<std::mutex> state(m_state_mx, std::try_to_lock);
            if (!state.owns_lock())
            {
                return;
            }
            m_map_frame_seq = seq;   // game-thread only; the publish side never reads it
            m_next_map_frame = now + std::chrono::milliseconds(400);
            try
            {
                PerfMax<std::atomic<long long>> perf{m_perf_map_frame_max_us};
                tick_map_seh(found);
            }
            catch (...)
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] map frame: C++ throw caught (frame skipped)\n"));
            }
            if (m_seh_new.exchange(false))
            {
                Output::send<LogLevel::Warning>(STR("[Lodestone] map frame: SEH caught AV #{} (frame skipped)\n"),
                                                m_seh_hits.load());
            }
        }
        auto tick_walks_seh(MapFind& found) -> void
        {
            __try
            {
                // Gather live-actor candidates before anything (including the fallback
                // driver) wants to read them.
                scan_live_candidates();
                find_map_timed(found);
                if (found.open)
                {
                    prefetch_poi();   // before the publish, so the game thread's first place has it
                }
            }
            __except (minimap_av_filter(GetExceptionCode()))
            {
                found.open = false;
                ++m_seh_hits;
                m_seh_new = true;
            }
        }
        auto tick_map_seh(const MapFind& found) -> void
        {
            __try
            {
                tick_map(found);
            }
            __except (minimap_av_filter(GetExceptionCode()))
            {
                ++m_seh_hits;
                m_seh_new = true;
            }
        }
        auto tick_map(const MapFind& found) -> void
        {
            // The per-frame EngineTick hook normally drives input + minimap + compass at
            // 30 Hz. It is the compass's ONLY driver once m_minimap_fast is set -- but on a
            // server that hook fires during the startup tick then goes silent when the
            // world loads, freezing the compass empty ("stopped showing things again",
            // Kenny). Detect that stall via the hook's heartbeat and re-drive from here at
            // the on_update rate (~3 Hz, the pre-per-frame behaviour that worked). The
            // staleness window keeps the two drivers mutually exclusive: the hook stamps
            // m_last_frame_hook every frame, so a live hook keeps this branch out; a dead
            // one lets it in within ~1 s. Never m_minimap_fast (hook never installed) also
            // routes here. The state lock (held by our caller) also keeps the two drivers
            // from ever overlapping, whatever the heartbeat says.
            const auto tnow = std::chrono::steady_clock::now();
            const std::chrono::steady_clock::time_point last_hook{
                std::chrono::steady_clock::duration{m_last_frame_hook.load(std::memory_order_relaxed)}};
            const bool hook_stalled =
                !m_minimap_fast || (tnow - last_hook) > std::chrono::milliseconds(1000);
            if (hook_stalled)
            {
                handle_minimap_input();
                refresh_live_nearest();   // live actor-layer scan + lucky alert (fallback driver)
                // Compass before minimap here too: tick_map_seh's __except would otherwise
                // skip the compass whenever the (fragile) minimap tick AV'd mid-transition.
                tick_focus();
                build_compass();
                tick_compass_strip();
                build_world_marks();
                tick_world_marks();
                build_minimap();
                tick_minimap();
            }
            // find_map ran before the lock (tick_walks_seh); the game thread may have run a
            // frame since, so prove the three widgets are still the ones it found.
            if (found.open && !(slot_live(found.root, found.root_idx) &&
                                slot_live(found.body_canvas, found.body_idx) &&
                                slot_live(found.mask, found.mask_idx)))
            {
                return;   // torn down in between: try again next tick
            }
            m_frame_bases = found.bases;   // screen_canvas reads it (build_panel, below)
            if (found.open && (found.map_kind != m_map_kind || found.map_name != m_map_name))
            {
                const MapBounds& b = found.have_bounds ? found.bounds : m_body_bounds[found.map_kind];
                Output::send<LogLevel::Default>(
                    STR("[Lodestone] map body: '{}' ({}), screen shows '{}', bounds ({:.0f},{:.0f})-({:.0f},{:.0f}) {}\n"),
                    found.map_name, found.map_kind ? STR("World Tree") : STR("main"), found.screen_map, b.min_x,
                    b.min_y, b.max_x, b.max_y, found.have_bounds ? STR("read") : STR("built-in"));
            }
            if (found.open)
            {
                m_map_kind = found.map_kind;
                m_map_name = found.map_name;
                if (found.have_bounds)
                {
                    m_body_bounds[found.map_kind] = found.bounds;
                }
            }
            UObject* const root = found.root;
            UObject* const map_body_canvas = found.body_canvas;
            UObject* const mask = found.mask;
            const bool map_open = found.open;
            m_map_shown = map_open;   // hud_root: a hidden HUD behind the map is expected
            if (!map_open)
            {
                // map closed: collapse our overlay once (widgets stay pooled). The map body
                // may already be gone with it -- a write into a freed widget does not fault,
                // so prove the canvas is alive first.
                if (m_layer_canvas && !m_collapsed)
                {
                    if (slot_live(m_layer_canvas, m_layer_canvas_idx))
                    {
                        Engine::ParamsSetVisibility vis{Engine::Vis_Collapsed};
                        Engine::call(m_layer_canvas, L"SetVisibility", vis);
                    }
                    m_collapsed = true;
                }
                m_menu_toggle_req.store(false);   // map closed: an F5 press is a no-op, not queued
                refresh_collected_closed();       // an effigy picked up just now leaves the compass
                return;
            }

            // ⚠ UE4SS object identity is only stable via full names (SPEC 2.3)
            const std::wstring full_name = mask->GetFullName();
            // A new body, or our overlay died under a body that kept its name: either way
            // the pooled dots went with it and must be rebuilt, never written to.
            if (full_name != m_canvas_full_name ||
                (m_layer_canvas && !slot_live(m_layer_canvas, m_layer_canvas_idx)))
            {
                // new map body instance: old widgets died with the previous tree
                m_canvas_full_name = full_name;
                m_layer_canvas = nullptr;
                m_layer_canvas_idx = -1;
                m_layer_slot = nullptr;
                m_dots.clear();
                m_reveal_queue.clear();   // indices point into the pool that just died
                m_guid_dots.clear();
                m_pending_layers.clear();   // a full re-place (m_placed=false below) supersedes them
                m_apply_pending = false;
                m_emit_cursor = 0;
                m_applied_zoom = 1.0;
                // Only the paint cursor resets: the dots died with the tree and
                // must be repainted, but m_tex_index holds textures, not widgets.
                // Those are pinned for the life of the process and survive the map
                // closing -- and the loader has already removed itself, so clearing
                // the index here would lose the icons permanently.
                m_icon_scan = 0;
                m_recheck_cal = true;   // re-evaluate on the new body, but KEEP the best so far
                m_tree_checked = false;
                m_placed = false;
                m_collapsed = true;
                // NOT the panel. It is parented to WBP_Map_Base, which OUTLIVES the
                // map body -- so dropping it here does not free it, it orphans it: the
                // old canvas keeps rendering on the still-alive base screen while we
                // build a second one that is the only one being polled. That is the
                // doubled legend. build_panel owns the panel's lifetime instead, keyed
                // on its own root's identity.
            }

            if (m_map_kind == 1)
            {
                // World Tree body: no boss towers to seed a fit, ~15 statues. Reuse the main
                // map's fit through project(); refitting here would only replace it.
                m_recheck_cal = false;
                if (!m_calibration)
                {
                    if (!m_tree_nocal_logged)
                    {
                        m_tree_nocal_logged = true;
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] World Tree map before any main-map fit (first run): switch to the "
                                "main map once\n"));
                    }
                    return;
                }
                if (!m_tree_checked)
                {
                    // Proof the shared-UV assumption holds: predicted Tree statues vs the
                    // fast-travel pins this body actually draws. Small px = right.
                    std::vector<Project::Vec2> pins;
                    read_pins(mask, L"WBP_Map_IconFTTower_C", pins);
                    if (!pins.empty())
                    {
                        m_tree_checked = true;
                        std::vector<double> d;
                        for (const auto& st : Data::kStatues)
                        {
                            if (!in_tree(st.x, st.y))
                            {
                                continue;
                            }
                            const auto q = project(st.x, st.y);
                            double best = 1e18;
                            for (const auto& pn : pins)
                            {
                                best = std::min(best, std::hypot(pn.x - q.x, pn.y - q.y));
                            }
                            d.push_back(best);
                        }
                        std::sort(d.begin(), d.end());
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] World Tree map: {} statues vs {} pins, nearest-pin px median {:.1f} "
                                "max {:.1f} (small = Tree dots line up)\n"),
                            d.size(), pins.size(), d.empty() ? -1.0 : d[d.size() / 2], d.empty() ? -1.0 : d.back());
                    }
                }
            }
            else if (!m_calibration || m_recheck_cal)
            {
                m_recheck_cal = false;
                std::vector<Project::Vec2> boss_pins, statue_pins;
                read_pins(mask, L"WBP_Map_IconTower_C", boss_pins);
                read_pins(mask, L"WBP_Map_IconFTTower_C", statue_pins);
                if (boss_pins.size() < 4 || statue_pins.size() < 100)
                {
                    if (!m_calibration)
                    {
                        m_recheck_cal = true;   // pins still populating, nothing cached: retry
                        return;
                    }
                    // else: keep the cached calibration and place with it this open
                }
                else
                {
                    std::vector<Project::Vec2> boss_world, statue_world;
                    for (const auto& p : Data::kBossTowers)
                    {
                        boss_world.push_back({static_cast<double>(p.x), static_cast<double>(p.y)});
                    }
                    for (const auto& p : Data::kStatues)
                    {
                        statue_world.push_back({static_cast<double>(p.x), static_cast<double>(p.y)});
                    }
                    const auto cand = Project::calibrate(boss_world, boss_pins, statue_world, statue_pins);
                    // Keep the BEST calibration across body swaps and REJECT a worse open.
                    // The transform is a fixed map property, but a server drops a boss/FT pin
                    // some opens -> farthest-pair picks the wrong seed correspondence and the
                    // whole fit blows up (seed 1106px, 27 outliers). Re-rolling every open was
                    // breaking a previously-good session; caching the best self-heals instead.
                    if (cand &&
                        (!m_calibration || cand->refine_residual_px < m_calibration->refine_residual_px))
                    {
                        m_calibration = cand;
                        save_calibration();
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] calibrated: seed {:.1f}px refine {:.2f}px ({} anchors)\n"),
                            m_calibration->seed_residual_px, m_calibration->refine_residual_px,
                            m_calibration->matched_statues);
                        // Good fit: refine <1px, max <~5px. Big max at a clustered worst_world
                        // = regional drift; many >50px / statue_pins far from world = the pin
                        // set shifted under our fixed anchors. worst_world is in game uu.
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] calibration detail: max {:.1f}px at world({:.0f},{:.0f}); {} of "
                                "{} matched >50px; statues world={} pins={} matched={}; boss pins={}\n"),
                            m_calibration->max_residual_px, m_calibration->worst_world.x,
                            m_calibration->worst_world.y, m_calibration->anchors_over_50px,
                            m_calibration->matched_statues, m_calibration->statue_world_n,
                            m_calibration->statue_pins_n, m_calibration->matched_statues,
                            m_calibration->boss_pins_n);
                    }
                    else if (cand)
                    {
                        Output::send<LogLevel::Default>(
                            STR("[Lodestone] calibration kept cached (refine {:.2f}px) over worse open "
                                "(seed {:.1f}px refine {:.2f}px, {} anchors >50px)\n"),
                            m_calibration->refine_residual_px, cand->seed_residual_px,
                            cand->refine_residual_px, cand->anchors_over_50px);
                    }
                    else if (!m_calibration)
                    {
                        log_once(L"calibration failed");
                        return;
                    }
                }
                if (!m_calibration)
                {
                    return;
                }
            }

            if (!ensure_layer_canvas(map_body_canvas, mask))
            {
                return;
            }
            sync_layer_geometry(mask);   // follow zoom / layout changes
            if (m_placed && !m_collapsed)
            {
                sync_dot_scale(mask);        // keep dots readable across zoom levels
                paint_icons_batch(400);      // stream icon textures in, non-blocking
            }
            if (!m_placed)
            {
                place_dots();
                apply_layer_visibility();   // honor toggles from the start
                log_player_context();
            }
            else if (m_collapsed)
            {
                // Collapse the on-layers before re-showing the canvas, then let
                // refresh_collected re-queue them: the dots stayed individually visible
                // across the close, so showing the parent would otherwise reveal a dense
                // layer all at once and spike Slate (the RedBerry crash, on reopen).
                collapse_shown_dots();
                Engine::ParamsSetVisibility vis{Engine::Vis_SelfHitTestInvisible};
                Engine::call(m_layer_canvas, L"SetVisibility", vis);
                m_collapsed = false;
                // Re-scan the live layers so a picked-up egg / just-unlocked tower drops out
                // (the static layers below m_live_begin are untouched). Must run BEFORE
                // refresh_collected: its apply_layer_visibility is what queues the freshly
                // re-emitted live dots for the budgeted reveal below.
                refresh_live_layers();
                refresh_collected();   // re-queues the on-layers -> drain_reveals stages
                // Every open, not just the first: m_placed only resets when the map
                // widget dies, so this is the only path a reopen takes. Logging it per
                // open is what makes it usable as a probe -- walk somewhere, reopen,
                // read the position.
                log_player_context();
            }

            // Reveal a bounded slice of any pending Collapsed->Visible flips this frame,
            // so a dense layer coming on (toggle or map-open) can't spike Slate.
            drain_reveals();
            tick_focus_ring();
            tick_hunt_labels();

            // F5 (game-thread consume): toggle the config popup. We are past find_map, so
            // the map is open. open/cancel set m_panel_relayout -> layout_panel renders below.
            if (m_menu_toggle_req.exchange(false))
            {
                m_menu_open ? cancel_menu() : open_menu();
            }
            // interface panel: build once, then poll toggles each tick
            build_panel(root);
            poll_panel();
            drain_pending_apply();   // apply debounced toggles once the click-burst settles
            if (m_panel_relayout)
            {
                m_panel_relayout = false;
                layout_panel();
            }
        }
    };
} // namespace CairnMap

#define MOD_EXPORT __declspec(dllexport)
extern "C"
{
    MOD_EXPORT RC::CppUserModBase* start_mod()
    {
        return new CairnMap::Mod();
    }
    MOD_EXPORT void uninstall_mod(RC::CppUserModBase* mod)
    {
        delete mod;
    }
}
