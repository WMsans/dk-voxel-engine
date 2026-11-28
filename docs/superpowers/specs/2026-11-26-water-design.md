# dk_voxel water — design

**Date:** 2026-11-26
**Status:** approved 2026-11-26
**Branch at start:** `chemistry` (`41f8450`)
**Prior specs:** `2026-11-14-engine-core-design.md` (voxel format, mesher), `2026-11-26-chemistry-design.md`
(the chemistry layer this ties into; its non-goals named water "a later project").

## Intent

Water in dk_voxel: a voxel material the player can place and dig, that later terrain generation can fill lakes
and seas with, and that takes part in chemistry. It does not flow or spread.

The look is the point. The user wants the water of the Minecraft shaderpack **Complementary Reimagined in its
"Unbound" water style** (`WATER_STYLE 3`), drawn as realistic water against the demo's cel-shaded terrain, the
way Breath of the Wild pairs soft painted water with toon-shaded surroundings. The reference project
`voxel-everything` has placed voxel water too; its behaviour carries over (ghost water, holes stay), its look
does not: the user finds it ugly because its ripple normal map visibly repeats.

## Reference images (from the user)

- The left half of https://www.complementary.dev/assets/img/editedScreenshots/styleComparison-notitle.png
  (Unbound; the right half is the "Reimagined" style the user does not want).
- https://www.complementary.dev/assets/img/newScreenshots/unbound1_coast.jpg

Linked rather than committed (they are Complementary's images). What they show, and what the shader must
reproduce:

- **Reflections dominate.** The trees, shore and buildings are mirrored crisply in the water, broken into
  wobbling, vertically stretched bands by the waves. This is screen-space reflection of the actual scene, with
  sky where the ray leaves the screen. It is the single most important feature; a sky-only reflection would miss
  the look.
- **Large, soft waves.** The distortion is mostly low-frequency rolling undulation, with finer ripple on top. No
  tile is visible anywhere, near or far.
- **Clear near, mirror far.** Close to the camera the bed (stone, sand, plants) is plainly visible through a
  pale, slightly milky blue tint; with distance and at lower angles the surface becomes a dark slate-blue mirror.
  The colour is desaturated blue-grey, not saturated teal.
- **Subtle caustics** as faint bright net patterns on the shallow bed.
- **No foam.** The water meets grass and blocks cleanly. The user ruled foam out entirely ("a bad artist habit
  from Wind Waker"): no shore line, no white edge anywhere.
- **A small, sharp sun glint** near the horizon, not a broad hotspot.

These images are the acceptance reference at the look checkpoint: the demo pond's shore view and distant view
are compared with them side by side.

## Goals

1. **Water is a voxel material.** Placed with the build tools, removed by digging, saved, streamed and mirrored
   into far levels like any edit. No new storage.
2. **Ghost water.** Bodies, the player and physics rays pass through it; it holds nothing up. Swimming and
   buoyancy are out (below).
3. **Dry holes (the user's choice, option A).** Every dig, tear or chemistry removal leaves air, including under
   or beside water. Digging a lakebed from above gives a dry pit with water walls around it. Nothing refills.
4. **The ground does not move.** Adding water to air changes nothing about the terrain mesh, its materials, its
   collision or its chemistry. Water at a shore meets the terrain with no visible gap.
5. **The Unbound look** (detailed under *Shading*): depth-dependent clarity and colour, multi-scale parallax
   waves that never read as a repeating tile, screen-space reflections with a sky fallback, refraction, a sharp
   sun highlight, caustics on the bed. **No foam** (the user's decision).
6. **An underwater view** after Unbound: fog toward the water colour, sky replaced by fog, a blue tint, a slight
   screen wobble, caustics on the ground, the surface seen from below.
7. **Cel stays off the water.** The cel pass's bands and outlines never land on water pixels. Terrain seen
   through water is cel-shaded terrain, refracted and tinted.
8. **Chemistry ties in.** Frost freezes water into Ice; Ice melts into water; terrain touching water is soaked
   whenever chemistry looks at it, so fire dies at the shoreline; a burning fragment dropped in water goes out.
9. **Ready for generated lakes and seas.** A `VoxelGenerator` can write water into air voxels with no format,
   mesher or shader change. No generator does so in this project.

## Non-goals

- Flow, spreading, refilling, pressure, waves that move geometry (the surface stays voxel-flat; waves live in
  the normals, as in Unbound).
- Swimming, buoyancy, drag, splashes, interaction ripples.
- Terrain generation of lakes and seas (later project; goal 9 only keeps the door open).
- Underwater light shafts (Unbound has them; left out for the frame budget, add later if the budget allows).
- A waterline split across the lens. The camera is either in water or not, sampled at one point.
- More liquid kinds (lava, swamp). The flag is per material, so a second liquid is possible later, but the
  shader and its knobs are water's.
- Copying Complementary's code or textures. Its license (Complementary License Agreement 1.8) forbids
  redistributing or modifying parts of the pack. This design reimplements its techniques from their
  description; constants quoted here are tuning values, and the wave texture is generated here.

## Anti-goals (a failure even if it works)

- The normal pattern visibly repeats (the user's complaint about voxel-everything).
- Dry views get measurably slower, or a water view loses 1080p 60 fps p99 on the M1 (`benchmarks/bench_render.gd`).
- Cel bands or outlines drawn over the water surface.
- The terrain under or beside water changes shape, material blend or collision because water was added.
- A gap of air, a seam or a double surface where water meets the shore, or between chunks.
- The voxel format, save compatibility, `selftest` or `tests/run_tests.gd` break.

## Constraints

- Godot 4.7 Forward+, godot-cpp, C++17, Jolt, as today. Metal on the M1 (no per-pass GPU timings; frame time only).
- Voxel = 2 bytes: `d` density (solid at `d >= 128`) and `m` material. Every existing consumer (mesher,
  collision, `raycast`, chemistry `Sim`, edits) decides solidity by `d >= 128` alone.
- One chunk mesh per 16³ chunk today, one surface, collision from the terrain triangles (`skirt_from` excludes
  skirts). Far levels are separate `Volume`s meshed by the same mesher.
- The cel look is a `CompositorEffect` (`demo/cel/cel_effect.gd`) at `EFFECT_CALLBACK_TYPE_POST_TRANSPARENT`
  that bands the colour buffer by luminance and draws outlines from depth/normals. As is, it would band water.
- Material slots: 32 in the terrain shader.

## Approaches considered

- **A. Water as a material in the existing grid (chosen, the user agreed).** A water voxel is an *air* voxel
  (`d < 128`) whose material is water. Every solidity test already reads it as air, so collision, raycasts,
  chemistry and the terrain surface ignore it for free; saves, streaming, far mirroring and edits carry it with
  no new path. The mesher builds a second, transparent surface where water meets air. Fits option A (dry holes)
  exactly. Weak spot: a voxel is terrain or water, never both, so the shore needs care (below).
- B. A separate sparse water layer beside the terrain. Lets water and terrain overlap, which mainly serves
  refilling holes or flooding a sea; the user chose dry holes. Costs a second store, a save format change, and
  every edit and rule reading two grids. Dropped.
- C. BotW-style flat water planes (a lake = a height and an extent). Cheapest to draw, but water could not be
  placed or dug voxel by voxel. Dropped.
- D. A custom RenderingDevice water renderer like voxel-everything's. Not needed: Godot's transparent pass gives
  a spatial shader the screen and depth textures every Unbound technique needs. Dropped.

## Design

### Data: the liquid flag and the water voxel (my call on the encoding)

- `VoxelMaterialDef` gains `liquid: bool` (default false). The demo's `materials.tres` gains a **Water** def
  with `liquid = true`, hardness 0, and chemistry properties (below). At most one def in a set may be liquid
  (the set reports an error otherwise); its id is the set's *water id*. Building with that id places water.
- **A water voxel is an air voxel with the liquid bit set: `{d < 128, m = 0x80 | x}`.** Bit 7 of `m` means
  "water here"; the low 7 bits keep the material the voxel already had (`x`). Air voxels near a surface carry the
  terrain's material with a non-zero density, and the mesher weights them in the material blend (`MatAcc`,
  `trilinear × D`), so overwriting `m` would change the shore's look and draining would leave a material-0
  halo. With the bit, the terrain pass reads `m & 0x7F` and sees exactly what it saw before; draining clears the
  bit and restores the voxel byte for byte. The density byte is never touched by water.
- Material ids are below 128 today (32 shader slots; check `LevelTerrain` and the material set enforce it), so
  no existing save has bit 7 set and saves stay compatible. A def at id ≥ 128 becomes an error.
- A voxel with `d >= 128` and the bit set is invalid; readers ignore the bit, and no edit produces one (an edit
  that makes a voxel solid clears it).
- Every reader of `m` as a material id (`hardness`, `inner`, the mesher blend, `raycast`'s material, chemistry's
  material lookups, `removed` reporting, fragments) masks with `0x7F`; only liquid-aware code reads the bit.
- Consequence: water occupancy is per voxel (0.5 m cells in the demo), with no sub-cell level. A flat water top
  sits half a cell above its top water voxel. Placed water shapes are voxel-resolution, smoothed by the water
  mesher (below). Accepted.

### Edits

- **Build with water** (`build_sphere/box/cylinder/mesh` with the water id) sets the liquid bit on every voxel
  inside the shape (`sd < 0`) that is air (`d < 128`), and changes no density and no low material bits. It
  never replaces terrain, and since no density changes, it clears no Hermite data.
- **Build with a solid material** into water works as today on voxels it makes solid (clearing the bit). Air-side
  band voxels whose material it repaints but leaves below 128 **keep the bit**, so the water hugs the new solid
  with no air shell around it.
- **Erase** (dig, tear, chemistry REMOVE) clears the bit on every voxel inside the shape (`sd < 0`) and sets
  `changed`. Drained water is **not** added to `removed`, which counts solid volume (debris is built from it), so
  draining makes no debris. Water has no hardness, so any power drains it. Terrain digs under water leave air
  (goal 3).
- **Smooth** never raises a water voxel to solid while keeping the bit: a voxel smoothing pushes to `d >= 128`
  loses the bit.
- `terrain_edited` fires for water edits as for any other.

### Meshing: two surfaces per chunk

- **Terrain pass:** unchanged density field, materials read as `m & 0x7F`. With no water in a chunk the terrain
  mesh is bit-identical to today's; with water added to air, and after it is drained again, it is still
  bit-identical, material blend included (goal 4, tested).
- **Water pass:** dual contouring over a derived field. A voxel is *filled* if it is solid (`d >= 128`) or water,
  *empty* if it is air without water. Emit only the quads whose sign-changing edge has a **water** voxel on its
  filled end. So water-air faces are drawn, terrain-air faces and water-terrain interfaces are not, and at a
  shore the water quad's last vertex sits on the union surface where terrain meets the waterline: the water
  surface runs into the terrain and the depth test hides the overlap. No gap.
- **Smoothing (builder's detail):** the water side of the derived field is binary; the builder may blur the
  water indicator (e.g. a 2³ or 3³ average) before contouring so placed balls are round rather than terraced.
  A flat top must stay exactly flat and at the same height across chunks.
- Water quads carry their own vertex data (position, normal; no material blend needed). The chunk gets the
  water triangles as a **second mesh surface** (or a second instance; builder's choice) with `water_material`.
  **No collision** is built from them. Skirts: if the water surface ends at a chunk-LOD border, it needs the
  same crack treatment as terrain; builder checks.
- LOD and far levels mesh water by the same pass. The cheap reject (uniform blocks all on one side) must also
  consider water, so a chunk of uniform water blocks under air is not skipped.

### Queries and API

- `VoxelWorld.water_material: Material` — the water surface shader (`addons/dk_voxel/voxel_water.gdshader`),
  like `material` for terrain.
- `raycast(origin, dir, max, hit_liquid := false)`: with `hit_liquid`, the ray stops at the first water voxel
  and returns its position, an up/face normal and the water id. Default behaviour unchanged. The demo's dig and
  build tools use `hit_liquid = true` so you can remove water at its surface and build on it.
- `get_liquid_level(point) -> float`: the y of the water surface above `point` in the same column of connected
  water (scan up through water voxels), NaN if `point` is not in water. Feeds the underwater view.
- `is_in_liquid(point) -> bool`.

### Shading: `voxel_water.gdshader` (the Unbound look)

A transparent spatial shader on the water surface: `blend_mix`, `cull_disabled` (seen from below when
underwater), `depth_draw_opaque` or none (builder's call against the underwater pass), not unshaded. It reads
`hint_screen_texture` and `hint_depth_texture`. All world-space, so continuous across quads, chunks and LODs.
Numbers below are Unbound's, as starting values; tune by eye.

1. **Colour and clarity.** Base colour a dark blue-teal, about `(0.13, 0.20, 0.27)` (a uniform). Opacity from
   the water thickness behind the pixel along the view ray, `t = scene_depth − surface_depth` (metres):
   `alpha = 0.25 + 0.75 · (1 − e^(−0.075 · t))`, then pushed to 1 at grazing angles by `fresnel⁴`. Shallow water
   is mostly clear, deep water fills in with colour.
2. **Wave normals that do not repeat.** One tileable 256² noise texture (RG = normal xy, A = height), generated
   here (a `NoiseTexture2D` with `seamless` and `as_normal_map`, or a small baking script; builder's call),
   sampled at **four scales spanning 80×**: 4×, 1×, ¼× and 1/20×, each drifting at its own speed
   (`2×`, `1×`, `½×`, `1/20×` of a base wind). The 1/20× layer is what stops the eye finding the tile. Weights
   about small 0.75, medium 1.7, big 2.0. Before sampling, a **4-iteration parallax offset** steps the uv along
   the view direction by the height of the medium and big layers, so waves read as having depth.
   Bumpiness is scaled by `(1 − 0.7 · fresnel)`, so waves flatten at grazing angles. Normals that would point
   into the water relative to the reflected ray are pulled back toward the geometric normal.
   - Side faces (placed water walls, edges of a raised ball) project on the dominant axis plane; the builder
     picks the projection (triplanar or the face's dominant plane). The top is what must look right.
3. **Reflections.** Screen-space reflection traced in the shader: reflect the view ray off the wave normal,
   march it against `hint_depth_texture` (start offset proportional to distance, as Unbound does), take
   `hint_screen_texture` at the hit. Fade at the screen edge and on misses into the **sky fallback** (Godot's
   radiance/sky reflection the material receives anyway, or a sky-colour uniform). Smoothness 1. Mixed by Fresnel
   (Schlick, F0 0.02).
4. **Sun highlight.** A sharp specular from a "light normal" built from the medium and small layers only, raised
   to a high power (Unbound: `pow(max(dot(n, l), 0) / max(dot(n_geo, l), 0.17) · 1.1, 4) · 0.24`), blending to a
   flat value as the texture mips down with distance so distant sparkles do not strobe. Uses the scene's
   `DirectionalLight3D`; through Godot's light pass or a uniform direction (builder's call).
5. **Refraction.** Offset the screen uv by a scrolling noise × `refraction_intensity` × `fov_scale / (3 + dist)`,
   scaled down by the water thickness (clamped to 1 m). Reject the offset if the sample there is in front of the
   water surface (a foreground object would leak in) or has no water in front of it.
6. **Caustics, seen from above.** The shader reconstructs the bed point behind the pixel and lights it with a
   caustic pattern made from the wave texture's gradients (two layers at scales 0.08 and 0.06 drifting in
   opposite directions, Unbound's construction), fading with thickness. Godot gives no hook into the shadow pass,
   so caustics are drawn on what the water shows, not cast by the light.
7. **Lighting on the surface.** The water should pick up the scene's sun and ambient (it is not unshaded), and
   cast **no shadow**, so a lake bed is not darkened as if roofed.

### Cel stays off the water

Move the demo's `CelEffect` from `POST_TRANSPARENT` to `PRE_TRANSPARENT` (or whichever callback comes after
the sky and before the transparent pass's screen-texture copy). Then the cel bands and outlines are applied to
the opaque scene only, the water's `hint_screen_texture` is the cel-shaded terrain, and water is drawn on top
of it untouched. **Builder must verify** in Godot 4.7 that the screen-texture copy for the transparent pass
happens after that callback; if it does not, find another way to give the water the cel-shaded image and keep
the cel off the water, and say what was done. Check what else transparent in the demo (flames, particles)
changes look as a result, and report it.

### Underwater view

Each frame the world or a small helper checks the active camera: `is_in_liquid(camera.position)`; if so,
`level = get_liquid_level(camera.position)`. That state drives:

1. **Fog.** Distance fog over every pixel toward a dark water fog colour, `1 − e^(−(d/48)²)` (Unbound with light
   shafts off), with the sky replaced by the fog colour. First choice: switch the `Environment`'s own fog to
   water values while underwater (Godot's fog already covers the sky), restoring the air values on exit. If
   Godot's fog curves cannot match closely enough, do it in the underwater pass instead.
2. **Tint and wobble.** Multiply the image by about `(0.80, 0.87, 0.97) · 0.85`; offset the screen uv by
   `0.00035 · intensity · sin((u + v) · 25 + 3t)`. A small `CompositorEffect` in the addon
   (`addons/dk_voxel/water/underwater_effect.gd` + its compute shader), active only while underwater, after the
   transparent pass.
3. **Caustics on the ground.** The terrain shader (`voxel_terrain.gdshaderinc`, so the cel variant gets it)
   adds the caustic pattern on surfaces below `level` while the camera is underwater, driven by two global
   shader parameters (`water_camera_in`, `water_camera_level`). `ponytail:` a point below the camera's water
   level counts as underwater even when it is in a dry cave under the lake; a per-column water map would fix it.
4. **The surface from below.** The water shader, on a back face (camera underwater), shows the refracted view
   above with reflection weight 0.5 and transmission falling off toward grazing angles
   (`1 − 0.9 · max(0.5 · √fresnel⁴, fresnel⁴)`), so the surface darkens toward the edges like total internal
   reflection. No depth fog from the surface shader while underwater (the pass does the fog).

### Chemistry

- **Water voxels hold chemical state.** `Sim` today gives state only to `d >= 128`; it also gives it to water
  voxels. Water's def: thermal conductivity like Ice's, rest temperature = world ambient,
  `freeze_temperature = 0`, `frozen_material = Ice`. A lake at rest costs nothing (only deviated cells are
  active).
- **Freezing:** a frost element over water cools water cells; the existing phase rule (`50_phase`) transitions
  them to Ice. A transition **from water to a solid material fills the voxel** (`d = 255`, `m = ice`, bit clear).
  Hermite edges touching it are cleared, as `apply_cells` does today. Water's `freeze_temperature` sits a little
  below Ice's `melt_temperature` (e.g. −1 °C vs 0 °C), so a cell at the threshold does not flip every tick.
- **Melting:** Ice's def gets `melted_material = Water`. A transition **from a solid to the water id empties the
  voxel and leaves water** (`d = 0`, `m = 0x80 | ice`). Ice that was placed in air melts into water standing
  where it was (no flow).
- **Soaking:** a rule (in `20_wetness`, or a new file) sets wetness to 1 for any active solid cell with a water
  voxel among its 6 neighbours, and water cells' own wetness is pinned at 1. Fire's existing `WET_OUT` then stops
  burning at the shore and under water. Shore cells at rest are not soaked until something activates them; the
  shader's wet look therefore shows only where chemistry has run. Accepted.
- **Fragments:** a tracked burning fragment overlapping water cells is pulled to wetness 1 by the existing
  fragment "in" exchange (water cells now hold state), so it goes out.
- `CellChange` needs no new field: `to` is a material id, and `apply_cells` decides fill/empty from whether
  `from` is a water voxel and whether `to` is the water id.

### Demo

- Water in the build palette (a material key) and a material for the dig/build tools with `hit_liquid`.
- `main.gd` places a pond on start in both profiles (a dug basin filled with water, like the ruins and trees
  it already places), and a raised water block somewhere to show side faces. `--shot` stages a pond view, an
  underwater view and a shore close-up.
- Frost tool over the pond freezes it; fire on ice melts it back to water.

## Testing

- **`selftest` (core, no Godot):**
  - Ground does not move: a chunk's terrain `MeshData` (material bytes included) is bit-identical before
    filling its air with water, while full, and after draining it; the drained voxels equal the originals.
  - Water surface: a water box on flat ground meshes a water top and sides but no face against the ground; its
    top is flat and continuous across a chunk border; a shore case leaves no gap (the water quad reaches the
    terrain surface).
  - Edits: water build never changes a density; a dig through water clears it and leaves air; a solid build
    inside water leaves the surrounding voxels water; a tear in water leaves a dry hole.
  - `raycast` passes through water by default and stops at it with `hit_liquid`.
  - Chemistry: frost freezes water to Ice (voxel filled); Ice melts to water (voxel emptied, water left); a
    grass fire spreading toward a pond stops at the shore; water at rest frees its storage.
  - Save round trip with water.
- **`run_tests.gd` (Godot):** a body falls through water to the floor; the water surface has no collision;
  `is_in_liquid` and `get_liquid_level` agree with the placed water; the chunk has two surfaces with the water
  material on the second.
- **Visual check (`--shot` captures, opened and looked at):** pond from the shore, pond from above at distance
  (tile must not be visible), grazing view (reflections), shore close-up (no gap, no white edge), underwater (fog,
  caustics, surface from below), frozen pond. A frame sequence for wave motion.
- **Cost** (my call on the bar, since `DynamicResolution` is always on and the procedural profile already runs
  below native scale): `bench_render.gd` gains a water view (across the demo pond) and an underwater view in
  both profiles.
  - **Level profile** (runs at render scale 1.0): water and underwater views at p99 ≤ 16.7 ms at scale 1.0.
  - **Procedural profile:** water views report p99 and the render scale picked; the scale must not drop more than
    one step below the same view without water.
  - **Dry views,** both profiles: no regression beyond the A/A spread against `41f8450` (interleaved A/B/A runs).
  - The knobs if it misses: SSR step count or half-resolution march, parallax iterations.

## Look checkpoint

The look is the point and it is judged by the user. The plan stops after the first surface-shader pass
(colour, waves, reflections, refraction, highlight, caustics, cel ordering, on the demo pond) and shows the user
the `--shot` captures and a short clip before the underwater view and the chemistry work build on it. Tuning
follows their notes.

## Decided with the user

- Uses: lakes and seas from terrain (later), placed and dug water, chemistry. No flow or spread.
- Option A, dry holes: digs always leave air.
- No foam at all.
- Look: Complementary Reimagined's **Unbound** water and underwater, against the cel-shaded terrain (the BotW
  pairing). Not the "Reimagined" water style.
- Approach A: water as a material in the existing voxel grid.

## My calls (the user may overrule)

- Ghost water; no swimming or buoyancy.
- The water voxel encoding: an air voxel with bit 7 of `m` set, keeping its own material in the low bits
  (per-voxel occupancy, no sub-cell level; material ids capped at 127; one liquid per material set).
- The cost bar (level profile at native scale; procedural by render scale) and the look checkpoint.
- Moving the cel pass before the transparent pass.
- Underwater light shafts left out.
- Caustics drawn by the water shader from above and by the terrain shader from below, with the dry-cave ceiling.
- The underwater effect and water shader ship in the addon, not the demo, so a game gets them.
- Water cells hold chemical state; Ice melts into water.

## Left to the builder

- Mesh layout (second surface vs second instance), skirt handling for water, the smoothing of the water field.
- The wave texture's generation and its numeric tuning; the SSR march (steps, thickness, fallback blend); side
  face projection.
- Which `Environment` fog settings reproduce the underwater curve, or doing it in the pass.
- Where the per-frame camera check lives (`VoxelWorld` or the effect).
- All numeric defaults beyond the Unbound starting values above.

## Deviations and measurements

- **Goal 1, far levels (final review).** Placed water does not mirror into far levels: they are filled from the
  generator only, so no edit reaches them. Placed water shows within `view_distance`; generated water shows in the
  far levels too.
- **Camera uniforms (final review).** With the caustics in `VoxelUnderwaterEffect` (Task 9), `VoxelWorld` pushes only
  `water_camera_in`, to the water material; the terrain push, `water_camera_level` and the terrain's
  `water_normal_tex` are gone (Underwater view 3 is superseded).

### Render order (Task 6 probe, Godot 4.7.2, Metal, M1)

Probe: a `CompositorEffect` whose compute fills the colour buffer with pure red, at each callback in turn, and
transparent quads (left half of the screen) outputting `textureLod(hint_screen_texture, SCREEN_UV, lod) + (0, 0,
0.5)` (top: `filter_nearest`, lod 0; bottom: `filter_linear_mipmap`, lod 2). The tint proves the quad was drawn.
Background clear (0.1, 0.2, 0.3), a green unshaded box.

| callback | right half (colour buffer) | left half (screen texture + tint) | copy sees the callback |
|---|---|---|---|
| none | (0.10, 0.20, 0.30) | (0.10, 0.20, 0.78) | - |
| `PRE_OPAQUE` (0) | (0.10, 0.20, 0.30) | (0.10, 0.20, 0.78) | (red cleared by the sky) |
| `POST_OPAQUE` (1) | red | (1, 0, 0.74) | yes |
| `POST_SKY` (2) | red | (1, 0, 0.74) | yes |
| `PRE_TRANSPARENT` (3) | red | (0.10, 0.20, 0.78) | **no** |
| `POST_TRANSPARENT` (4) | red | red (quad overwritten) | - |

So the order is: opaque, sky, `POST_SKY` callback, **screen-texture copy (with its mips)**, `PRE_TRANSPARENT`
callback, transparent pass. A `hint_screen_texture` read in the transparent pass does **not** see a
`PRE_TRANSPARENT` effect; it would see a `POST_SKY` one.

### Screen-texture copy cost (1080p, M1)

1920x1080 `SubViewport`, VSync off, GPU-bound by an opaque full-screen quad with a sin loop (light scenes are
display-capped at ~8.0 ms on this machine). Interleaved A B A C A D, 5 rounds, 400 frames each after 60 warm-up
frames. Frame ms:

| load | A: nothing | B: full-screen quad reading `hint_screen_texture`, `filter_linear` | C: same, `filter_linear_mipmap` | D: same quad, no screen texture |
|---|---|---|---|---|
| 300 iters | p50 18.171, p99 18.624 | p50 20.096, p99 20.557 | p50 20.092, p99 20.574 | p50 18.692, p99 19.126 |
| 150 iters | p50 9.617, p99 10.117 | p50 11.558, p99 12.037 | p50 11.557, p99 12.074 | p50 10.135, p99 10.628 |

A/A spread across rounds ≤ 0.03 ms. Using the screen texture costs **1.93 ms** p50 over nothing, **1.42 ms** over
the same transparent quad without it, at both loads; the filter makes no difference (Godot builds the mip chain
either way).

### Decision: `scene_color_tex`

Neither condition holds (copy precedes `PRE_TRANSPARENT`; cost 1.4-1.9 ms > 1.0 ms). The water reads a scene-colour
copy made by a compositor effect at `PRE_TRANSPARENT`, after the cel pass, without mips, exposed as a
`Texture2DRD` uniform `scene_color_tex` on `water_material`. `hint_depth_texture` is used as planned.

### Cel pass before transparents

`CelEffect` now runs at `PRE_TRANSPARENT` (in `cel_effect.gd` and in `demo/main.tscn`, which stores the callback
and overrides `_init`). Beauty shots (`--shot`, both profiles) against a capture of `db46db0` (terrain as
`41f8450`): the shots differ from run to run at HEAD itself (camera settle; up to 354k pixels > 8/255 between
two HEAD runs), and where the poses matched (level views 1 and 2) the new capture is pixel-identical to a HEAD
capture, view 0 within 167 pixels ≤ 8/255. Terrain unchanged.

Transparent things: the only one in the demo is the fire tool's flames (`GPUParticles3D`, additive, unshaded,
untextured square billboards). Same frame, flames frozen, cel at the old and new callback:
- Before, the cel ramp posterised the flames into the flat bands of the surface behind them and outlines could
  land on them; the flame mass read as one flat orange band.
- Now they are drawn raw over the cel image: the additive quads keep their own colour, overlap toward white, get no
  outline, and their **square shape shows** (the material has no texture; the ramp used to hide it). A soft
  round flame texture would fix that if it matters.
- Glow, tonemap and adjustments are applied after both callbacks and are unaffected.

### Scene-colour copy (Task 7, Godot 4.7.2, Metal, M1)

`VoxelSceneColorEffect` (`addons/dk_voxel/water/scene_color_effect.gd`) runs at `PRE_TRANSPARENT`, after `CelEffect`
in the same `Compositor` array, and copies the colour buffer into an RGBA16F texture it owns, exposed to
`water_material` as `scene_color_tex` (a `Texture2DRD`).

- **Array order is run order.** With the water shader temporarily writing `scene_color_tex` straight through
  (`EMISSION = scene_color_tex`, `ALBEDO = 0`, `ALPHA = 1`), effects `[Cel, SceneColor]` make the pond invisible
  (the copy is the cel image; emission passes 1:1), and `[SceneColor, Cel]` show the un-cel'd, smoothly lit bed
  inside the pond outline.
- **Compute, not `texture_copy`:** the colour buffer lacks `TEXTURE_USAGE_CAN_COPY_FROM_BIT`, so the copy is an
  8x8 compute `imageLoad`/`imageStore` (`scene_color.glsl`).
- **The texture swap is deferred to between frames.** Replacing the `Texture2DRD`'s texture inside the render
  callback dropped the material's uniform set under the transparent draws already queued ("Uniforms were never
  supplied for set (3)", once per water instance). On a resize the new copy is made at once and swapped in with
  `call_deferred`; the water reads the old copy for that one frame.
- **Cost:** level profile, the pond shore view, 1920x1018 window (clipped by the display), render scale 1.0
  (`DynamicResolution` paused), VSync off; 5 rounds of A (effect on) / B (off) / X (copy dispatched 10x) / B,
  300 frames each after 30 warm-up. Frame ms p50 (p99): A 13.688 (14.675), B 13.168 (14.182), X 18.405 (19.473);
  per-round A/A spread <= 0.03 ms, B/B <= 0.09 ms. **One copy costs 0.52 ms** (A - B, and (X - B) / 10 agree),
  against 1.42 ms for the screen-texture copy it replaces. Metal reports no viewport GPU time (0.0).

### Water shader (Task 7)

- `shadows_disabled` is **not** in the render mode, a deviation from the plan: in Godot it stops the material from
  *receiving* shadows, so water over a shadowed bed was lit as if in sun (a pale patch over the mountain's shadow).
  Casting is already off on every water instance (`VoxelWorld`), which is what the spec asks for.
- Composition: `ALPHA = 1`; the water colour goes in `ALBEDO` (lit by the scene) times the opacity, the refracted
  `scene_color_tex` in `EMISSION` times the rest. So Godot's lighting applies to the water colour only.
- `VoxelWorld.push_water_camera` passed the `water_normal_tex` *object* to `RenderingServer.material_set_param`
  (error "p_value.get_type() == Variant::OBJECT"); it now passes the texture's RID.

### Task 7 review round 1

- **Shore fade (deviation from Shading 1):** after `alpha = mix(alpha, 1, fresnel^4)` the shader multiplies
  `alpha *= shore_fade`. Without it alpha at the waterline is the 0.25 floor raised by fresnel^4 (~0.57 at the grazing
  shore views), a hard ellipse around every shore. Clarity, not foam. Task 8 multiplies its reflection and highlight
  by the same `shore_fade`.
  - Top faces: `smoothstep(0, max(shore_fade_depth, 6 * fwidth(depth_v)), depth_v)`, `depth_v` = the water level
    minus the bed's world y from the unrefracted depth sample; uniform `shore_fade_depth = 0.75` m. Side faces:
    `smoothstep(0, 0.15, t)`.
  - Round 1 faded on `t` (0.15 m along the ray) for every face. That fails at far and grazing banks: one pixel there
    spans ~0.2 m of ray, so the fade fit in under a pixel (r1l_3 far bank: luminance 132 -> 105 in 1 px). Fading on the
    vertical depth, with the fwidth floor keeping the ramp at least ~6 px wide, fixes it. Luminance profiles across
    the banks (round 1 -> round 2): level far bank (col 1100) max 1-px step 26 -> 3, 10-90% width 3 -> 24 px; level far
    bank centre (col 960) 36 -> 3, 0 -> 17 px; procedural far bank (col 1000) 76 -> 9, ramp ~1 -> ~27 px; procedural
    right bank (row 600) 11 -> 2 over 70 px; procedural left bank (row 640) 14 -> 3, 5 -> 98 px. The remaining
    sharp steps in those views are terrain: the cel outline on the near bowl lip, the mountain's cel shadow band, grass
    flecks, the same in a dry part of the frame.
- **`water_color` is `source_color`** (sRGB (0.13, 0.20, 0.27), linear ~(0.015, 0.033, 0.06)); as a plain vec3 it
  displayed as light grey.
- **Fallback without a live copy:** `uniform bool scene_color_ready` (default false), set by
  `VoxelSceneColorEffect` before each frame to "a copy is shown and the effect is enabled". When false the shader is
  plain alpha blending (`ALBEDO = water_color`, `ALPHA = alpha`, no emission, no refraction): the editor, the frame
  before the first copy, `bench_render`'s no_post/minimal settings. On free the effect points the Texture2DRD at
  nothing before freeing its copy, and frees copies still waiting for a swap.
- **The copy is gated on water in view.** `VoxelWorld.is_water_in_view()`: a shown water instance's bounds intersect
  the active camera's frustum. VoxelWorld evaluates it on `RenderingServer.frame_pre_draw` (after every node moved the
  camera) and publishes it as meta `water_in_view` on `water_material`; the effect skips its dispatch when it is false
  (no meta = always copy). Dry view (level spawn, looking south off the island; `is_water_in_view` false), 1920x1018,
  scale 1.0, VSync off, 5 rounds A (effect in the compositor) / B (removed), 300 frames: frame ms p50 (p99) A 8.657
  (9.738), B 8.636 (9.767); per-round p50 A 8.61-8.69, B 8.56-8.71. **No measurable dry-view cost** (+0.02 ms p50,
  -0.03 ms p99, inside the spread). These frames are light (near the ~8 ms display floor seen in Task 6), but with the
  gate closed no GPU work is issued at all; what is left is one meta read per frame. Water views still pay the 0.52 ms.

### Water shader part 2 (Task 8)

- **Composition.** `F = (0.02 + 0.98 (1 − n·v)^5) · shore_fade` (Schlick on the wave normal, faded at the shore like
  the opacity). With the scene copy: `ALBEDO = water_color · α · (1 − F)`, `EMISSION = scene(uv) · caustic · (1 − α) ·
  (1 − F) + reflection · F`, `ALPHA = 1`. Without it: plain blending with `ALPHA = 1 − (1 − α)(1 − F)` and the sky
  reflection only (no SSR, no caustics). `ROUGHNESS = 0`, `METALLIC = 0`, `SPECULAR = 0` and a custom `light()`
  (Lambert diffuse + the highlight), so an environment with sky reflections on cannot add a second reflection.
- **SSR** as the brief (start offset `n · (dist · 0.025 · (1 − (1 − n·v)) + 0.05)`, `ssr_steps` linear steps over
  `ssr_max_distance`, 4 bisections). A hit is a step behind the depth buffer by less than `max(1.5 · |step.z|, 0.3)`
  m (deeper = an occluder the ray passes behind). Rays toward the camera stop 0.1 m short of the near plane. A ray
  leaving the screen is a miss; a hit fades out within 6 % of the screen edge.
- **Sky fallback:** uniforms `sky_color` (zenith, `source_color`, default the demo sky's top (0.16, 0.36, 0.78)),
  `sky_horizon_color` (0.72, 0.82, 0.92) and `sky_curve` 0.15, the gradient formula of Godot's
  `ProceduralSkyMaterial`, so grazing reflections read as the pale horizon, not a flat colour. No sun disk in it
  (the highlight is the sun).
- **Sun highlight (interpretation).** The brief's `pow(max(n_l·l, 0) / max(n_geo·l, 0.17) · 1.1, 4) · 0.24` is ~0.35
  on flat water, a broad factor, not a glint by itself. It scales a sharp GGX lobe on the light normal
  (`D · F · NdotL / (4 (v·h)²)`, GGX α 0.015, Schlick F0 0.02), and blends to 0.24 as the small layer mips down
  (`smoothstep(0.5, 3, textureQueryLod)`), where α also widens to 0.1 so distant pixels average their glints
  instead of strobing. Through `light()` (the scene's DirectionalLight3D, shadowed), ignoring the light's specular
  amount (the demo sun has 0 for the cel look). Hidden where SSR hit the scene, faded by `shore_fade`.
- **Caustics:** brief's formula, `· shore_fade`, through top faces only (through a side face the scene is behind the
  water, not under it). `water_caustic` now returns its net from the divergence's **zero crossings**
  (`pow(1 − min(|c| / 0.35, 1), 3) · 0.65 + 0.35`): the old mapping of the divergence itself saturated over half the
  bed into soft blobs, not a net.
- **Cost (first pass, superseded by round 1 below).** Level shore view only: A 14.930 (15.939) / B 12.092 (13.202).
- **Lake scale:** `--shot` in the procedural profile digs a 120 x 120 m basin 2.5 m deep at (0, 0, -110) and views it
  from 25 m up. Neither the beauty capture nor a debug render of the wave normal shows a repeating tile.

### Task 8 review round 1

- **Side faces: thickness capped.** Through a side face `t` is the distance to whatever is behind the water (the sky
  behind a raised block gave α = 1, navy with a hard edge at the skyline). `t = min(t, side_thickness)` on side faces
  (uniform `side_thickness = 3.0` m), after the refraction.
- **The demo pond stood above the ground on the procedural plateau's edge.** Debug render (shore_fade, F, SSR hit as
  RGB) of the far bank: the top face kept shore_fade 1 to its very edge and the water's side faces stood over the
  falling ground, so a faceted wall and an edge-on, F ≈ 1 rim showed (the pale dashed line). Cause: placement, not
  the shader; water fills any air inside the 7.6 m cylinder below the level, and the ground there dipped up to 1.84 m
  below the level. Fix in `demo/main.gd` `_build_pond`: after digging, 48 rays around the rim at 8 m; where the ground
  is below the level + 0.3 m, a 1.6 m sphere of the ground's own material (centre 1.2 m below the level) builds a berm
  first. Tried and dropped: lowering the level under the lowest rim point (the level fell 1.74 m and only the central
  hole held water) and searching nearby sites for a level rim (the best still dipped 1.46 m, and the pond moved into
  the ruins' views). The level profile's pond needs no berm.
- **SSR miss:** a ray that ends without a hit but went behind the scene somewhere takes the colour at its first such
  sample instead of the sky (sky slivers along waterlines). The march length toward the camera is clamped to at
  least 0.01 m, and a step that reaches within 0.01 m of the eye plane ends the march.
- **SSR steps (deviation from the brief's 24 linear):** `ssr_steps = 10`, each step 1.3x the last (`SSR_GROWTH`), so the
  near reflection keeps a fine step (1.4 m at 60 m reach) and the far end is still reached. The march is skipped
  where `F < 0.025` (views steeper than ~40 degrees over the water) and its weight fades in up to `F = 0.05`.
- **Parallax 2 iterations** (spec: 4), the water height texture without anisotropic filtering, caustics skipped
  where their weight is under 0.01 and read at one queried mip (`textureLod`). All for the budget. (A highlight
  early-out outside its lobe was tried and removed in round 2.)
- **Cost, three views** (method as above: level profile, 1920x1018, scale 1.0, VSync off, 5 rounds of A water /
  B no water, 300 frames each). Frame ms p50 (p99), final shader:

  | view | A (water) | B (dry) |
  |---|---|---|
  | shore | 14.375 (15.397) | 12.081 (13.149) |
  | grazing (0.5 m over the water at its edge) | 15.416 (16.476) | 11.103 (12.183) |
  | sun (3 m up, looking down toward the sun) | 15.920 (16.814) | 13.150 (14.272) |

  With the first pass's shader (24 linear steps, 4 parallax iterations): grazing 16.384 (17.358), sun 16.417
  (17.281). **The sun view is still 0.1 ms over 16.7 at p99** (a repeat run: 16.97). It is not the SSR: with
  `ssr_steps = 1` the same view measured 16.70, and a water shader reduced to one scene-colour tap (plus Godot's
  lighting and the copy) 15.90. That view is heavy dry (14.27 ms p99) and the water covers most of the screen; what is
  left is the transparent pass itself and the wave/refraction maths. Anisotropic filtering of the normal texture
  measured no cost. Remaining levers: half-resolution water shading, fewer wave taps, or accepting the level
  profile's DynamicResolution there.

### Task 8 review round 2

- **Highlight early-out removed.** The round-1 cutoff `nh > 1 − 8α²` was a hard threshold. At α 0.015 the GGX tail
  there (about 0.35 % of a very bright peak) still shows, so the glint had flat pale lobes with crisp outlines over the
  hole and the bed. The lobe now runs everywhere. Sun views, same method, frame ms p50 (p99): level **15.945 (16.864)** /
  dry 13.283 (14.336), still about 0.16 ms over 16.7 as in round 1 (with the early-out: 16.81-16.97, the same within
  run-to-run spread). Procedural at scale 1.0 (it normally runs under DynamicResolution): 19.251 (21.906) / dry 16.055
  (19.525).

### Underwater (Task 9)

- **Fog: Godot's own, depth mode.** Godot 4.7's depth fog is `pow(smoothstep(begin, end, d), curve) * density`. With
  begin 0, end `1.927 / k`, curve 0.79 and density 1 it is within 0.03 of `1 − e^(−(k d)²)` at every distance
  (k = `VoxelUnderwater.fog_density`, 1/48 by default: end 92.5 m). `fog_aerial_perspective` 0 so the fog is the
  plain water colour, `fog_sky_affect` 1. All nine fog fields are saved on entering and restored on leaving (and on
  leaving the tree).
- **Back face only while the camera is in water.** The branch is `below = !FRONT_FACING && water_camera_in` (the
  uniform VoxelWorld already pushes to `water_material`): with the camera in air a back face is the far wall of a
  raised block, shaded as before (review round 1; the first version shaded those as underwater and broke the block).
  Below: no water body (alpha 0), no shore fade, reflection weight `0.5 · F`, an SSR miss takes `water_color`,
  transmission `× (1 − 0.9 · max(0.5 · √f⁴, f⁴))`.
- **Snell's window (interpretation).** With the sky under the fog, the scene copy's sky is the fog colour, so from below
  the surface showed a flat navy sheet. Below: past the critical angle (`refract(-v, n, 1.33)` is 0) the surface shows
  `water_color` (the mirrored, fogged water), whatever is above; inside it, where the refracted sample is sky (depth 0),
  the sky gradient along the refracted ray. Looking up shows a bright sky disc with wavy edges, the water colour around
  it; terrain above the water shows only inside the disc.
- **Caustics after the cel pass (ruling, review round 1).** In the terrain shader the cel ramp banded them away (lit ground
  sits in the ramp's top band, where any brightening is lost). They are now in `VoxelUnderwaterEffect`'s pass, after cel:
  the pixel's own depth gives its world position (no race with the in-place write); where it is below the camera's water
  level and not sky, the colour is multiplied by `1 + (water_caustic − 0.5) · e^(−(k d)²)` (the fog's transmittance, so
  fogged distance is not brightened). `water_caustic` is ported to GLSL (keep in sync); its mip comes from the pixel's
  ground footprint (nearer neighbour per axis). VoxelUnderwater feeds the level, `wave_speed` and `water_normal_tex` from
  `world.water_material`, the fog k and the time. The terrain shader and VoxelWorld are back to Task 8's. On vertical
  walls the world-xz pattern streaks vertically.
- **Tint and wobble:** the same pass, `POST_TRANSPARENT`, after a compute copy of the colour buffer (`scene_color.glsl`);
  the snapshot is read bilinear (the offset is ~1.3 px at 1080p).
- **Cost.** Level profile, the pond, 1920x1018, scale 1.0, VSync off, 5 rounds of A (underwater as shipped) / B
  (`VoxelUnderwater` off: air fog, no effect; the camera is still under the surface, so the back face still runs), 300
  frames each. Frame ms p50 (p99): across the bed A 16.424 (**17.365**) / B 15.391 (16.392); straight up A 15.763
  (**16.750**) / B 14.819 (15.914); grazing up A 16.013 (**17.020**) / B 15.050 (16.131). Fog, tint, wobble and caustics
  cost ~1.0 ms p50 (two full-screen RGBA16F passes, bandwidth-bound like the scene copy's 0.52 ms, plus 5 depth taps and
  6 wave taps on underwater pixels). All three views are over 16.7 at p99.

### Carried from Task 9 (recorded here)

- Underwater caustics are drawn by `VoxelUnderwaterEffect` after the cel pass, not by the terrain shader (Design,
  *Underwater view* 3): the cel ramp banded the terrain-side version away. The effect fades them on steep faces
  (`smoothstep(0.3, 0.7, |n.y|)` from the depth footprint) and with the fog's transmittance, and skips the surface
  band (`wp.y < level − 0.05`). The terrain shader has no water code.
- The back face draws Snell's window: the sky gradient along the refracted ray inside it, `water_color` past the
  critical angle.
- The back-face branch is gated on `water_camera_in` (with the camera in air a back face is a raised block's far wall).
- The fog-restore test bobs 7 times, not 6: the brief's 6 ends under water, where "restored after leaving" cannot hold.

### Demo chemistry, benchmarks and budget (Task 10)

- **Frozen pond.** Ice's `melted_material` is now 22 (Water); Water's freeze props were set in Task 7 (freeze at −1 °C
  to Ice). `--shot` ends with `<shot>_frozen_0` (a frost element, radius 8 m at −40 °C for 3 s, over the pond, then
  4 s) and `<shot>_melted_0` (the fire tool's element, radius 3 m, on the ice, then 4 s): the pond turns to an ice
  sheet, and the fire melts a hole back to water. The ice reads as a flat pale-blue slab; the melted hole shows water
  with reflections (procedural) or the clear bed through it (level, seen steeply).
- **Pond views shared.** `main.gd`'s `pond_views()` / `underwater_views()` are the `--shot` views; bench_render
  measures shore, grazing and sun over the pond and the three under it, each as shipped (`full`) and `dry` (water
  collapsed off-screen, scene copy off, `VoxelUnderwater` stopped). A water view waits 2.5 s after placing so
  DynamicResolution recovers from the dive's first-frame hitch. bench_render's `apply_setting` leaves
  `VoxelUnderwaterEffect` off in air (it used to switch every compositor effect on, which would have run the
  underwater pass over the dry views). Every row records `render_scale_min` too.
- **Budget levers (both kept; neither changes a pixel's maths).** Level profile, render scale 1.0, interleaved
  probe (`scratchpad/t10/t10_probe.gd`, 3 rounds × 300 frames per phase), frame ms p50:
  1. *The cel pass writes the scene copy.* `VoxelSceneColorEffect.provide_copy(render_data)` hands a look pass ahead
     of it the copy texture; `CelEffect` (export `scene_color`) stores its result there as well as in the colour
     buffer, and the copy effect skips its own dispatch that frame. Sun view 15.94 → 15.52 (−0.42). Bit-identical
     data: the same value goes to both images.
  2. *Unshaded water while the camera is in water.* `voxel_water.gdshader` is now a thin file over
     `voxel_water.gdshaderinc`; `voxel_water_under.gdshader` includes it with `WATER_UNSHADED` and `unshaded`.
     `VoxelUnderwater` swaps the water material's shader to it on entering and back on leaving (only when it is
     `voxel_water.gdshader`; parameters live on the material and carry over). From below the lit part is exactly 0
     (alpha 0, the light normal faces away from the sun), so the unshaded output equals the shaded one; measured
     mean colour of the up and grazing views agrees to 0.2/255. Across 16.42 → 14.88 (−1.54), up 15.69 → 12.29,
     grazing up 16.02 → 13.79. The lit pass on a water pixel costs ~1.7 ms at this coverage (unshaded vs shaded:
     −1.79 across, −1.69 sun), of which shadow sampling 0.42.
     Ceiling: a front face drawn while the camera is in water is unlit (the water body gets no sun or ambient). That
     shows where no surface of this body covers it or it sorts in front: a dry pit dug inside the water, a nested or
     raised body seen from below, and the plain-alpha fallback without a scene copy (it blends instead of covering).
     None is in the demo's views. The swap follows a replaced `world.water_material` and is undone on leaving, on
     leaving the tree and when the node is disabled (fix round 1).
- **Levers measured and not taken** (saving p50, ms; view):
  - SSR skipped from below: −0.64 across, −0.65 grazing up, 0 up. Visible: the surface's underside loses the mirrored
    bed (total internal reflection), it goes flat navy (`t10/cmp/ab_across.png`, `ab_ugrazing.png`).
  - SSR from below at 5 steps / 20 m: −0.19 across, −0.08 grazing up.
  - Parallax 1 iteration −0.05, none −0.10; above-water caustics off −0.15; highlight off −0.30; diffuse off −0.30
    (sun view). Lambert moved into the specular term: 0. Precomputing the GGX in `fragment()`: 0. Shadows off −0.41
    (the look keeps shadows on water).
  - SSR depth from the z row only (exact): −0.03. SSR without bisection from below: −0.18 across.
  - Underwater effect: its snapshot copy costs 0.57, its pass 0.61 (caustics 0.11 of it).
  - An R11G11B10 scene copy: Texture2DRD cannot wrap the format (the water read a placeholder), dropped.
- **Formal numbers (bench_render, DynamicResolution active, 1920x1018).** Level, frame ms p50 / p99, two interleaved
  runs (`render_2026-11-27T11-24-02`, `T11-27-36`) around a `41f8450` run (`T11-25-10` in that worktree), all at
  render scale 1.0:

  | view | full | dry |
  |---|---|---|
  | water shore | 13.91–13.92 / 14.84–14.92 | 12.06–12.08 / 13.08–13.41 |
  | water grazing | 15.06 / 15.97–15.98 | 11.01–11.19 / 12.23–12.29 |
  | water sun | 15.54–15.58 / **16.45–16.68** | 13.21–13.22 / 14.24–14.29 |
  | underwater across | 14.82–14.83 / 15.99–16.12 | 12.61–12.62 / 13.53–13.60 |
  | underwater up | 12.30–12.37 / 13.46–13.54 | 9.30–9.34 / 10.48–10.52 |
  | underwater grazing | 13.81–13.86 / 14.81–14.96 | 11.00–11.16 / 12.32–12.42 |

  All under 16.7 at p99. The sun view is the tightest: 16.41–16.70 over six runs (spread 0.29 ms; `T11-51-20`, fix round 1, read 16.70). In one of
  the earlier full-profile runs the across view dipped to scale 0.95 during its frames (`render_scale_min`); the
  probe at a pinned 1.0 reads 14.88 / 15.92 there. Procedural: every water and underwater view runs at the 0.70
  floor, `full` and `dry` alike, so no DynamicResolution step is lost to water (p50 13.0 vs 11.7–12.4).
  Dry views against `41f8450`: `no_post` and `minimal` within ±0.1 ms p50, the evidence of no regression; the pond is
  in all three fixed level views, so their `full` rows cost 0.4–0.6 ms p50 more (the water). The new `dry` rows (water
  hidden) read 0.2–0.4 ms below the old `full`, but they are not like for like: the pond's bowl stays dug. The level
  `play walk+dig` row is +0.5–0.9 ms p50: the pond, 13 m from the spawn, is in view on part of that circling walk
  (`water_in_view_frames` in the play rows counts the frames). Run-to-run spread A1 vs A2: ≤ 0.1 ms p50 and ≤ 0.45 ms p99 on the views (play rows more, they move).
