# dk_voxel

A destructible voxel terrain engine for Godot 4.7 (GDExtension, C++17). One node, `VoxelWorld`.
The technique is the one Donkey Kong Bananza ships: a sparse signed-distance grid with optional Hermite
data, meshed by dual contouring with QEF vertices and octree-collapse LOD.

```
./build.sh --test                                   # library + core self-test
godot --path ../..                                  # play the demo
godot --headless --path ../.. -s tests/run_tests.gd # engine tests (physics included)
godot --path ../.. -- --shot=/tmp/shot.png          # three staged screenshots + fps
```

The demo's scripts are separate pieces you can copy into a game one at a time. Each one needs only a
`VoxelWorld` (or nothing) and is wired up in `demo/main.tscn` / `demo/main.gd`:
`voxel_tools.gd` (dig/build/smooth/bomb tools, `dug` signal), `voxel_debris.gd` (fragments from an edit
result), `bomb.gd` + `bomb.tscn`, `player.gd` (fly/walk body, no voxel code), `voxel_util.gd` (ground
raycast, `wait_ready`, glb stamping, shader `prewarm`), `beauty_shot.gd` (`--shot` views), `hud.gd` (stats,
controls, gold), `dynamic_resolution.gd` (render scale that holds 60 fps), `cel/` (`CelEffect`, the
cel/outline/leaf compositor pass and its light; `cel_environment.gd` applies it). `main.gd` builds the demo
world: profiles, spawning, the ruins, hut, pond and trees.

## Using it

One node, `VoxelWorld`; generators are `VoxelGenerator` resources. Set the properties, `add_child`,
then `reset()`. Edits are main-thread calls; meshing runs on worker threads and edited chunks jump the
queue. An edit's new mesh shows the frame it is meshed; its collision shape follows within a few frames
(see *Frame budget* below), and `is_area_ready(aabb, true)` waits for it.

```gdscript
var world := VoxelWorld.new()
world.cell_size = 0.5                     # metres per voxel
world.bounds_size = Vector3i(32, 8, 32)   # 16³-cell chunks from the origin; zero = endless
world.generator = DemoTerrainGenerator.new()
world.material_set = my_material_set      # a VoxelMaterialDef per material id
world.material = my_shader_material       # see voxel_terrain.gdshader
world.save_directory = "user://saves/slot1/overworld"   # empty = nothing reaches disk
add_child(world)
world.reset()                             # rebuild with the current properties

var viewer := VoxelViewer.new()           # terrain streams around this node, not the camera
viewer.view_distance = 160.0              # metres
viewer.vertical_view_distance = 96.0
viewer.collision_distance = 40.0
player.add_child(viewer)
```

Properties:

- `cell_size` — metres per voxel, default 0.5.
- `bounds_size` — the world in chunks from the origin. `Vector3i.ZERO` (the default) is endless: chunks
  stream in around the viewers and unload behind them.
- `generator` — a `VoxelGenerator`, the terrain generation profile; none means air. Two ship with the addon:
  - `DemoTerrainGenerator` — procedural hills, caves and ore (`seed`, `height`); suits an endless world.
  - `LevelTerrainGenerator` — a hand-made level from Blender (`level_path` to a `.dkvl`); see
    [Hand-made levels](#hand-made-levels-from-blender). Size a bounded world from `get_level_size()`;
    `get_spawn_point()` is the level's `Spawn` object.

  Swap profiles by assigning another resource and calling `reset()` (the demo's P key does this).
- `material_set` — a `VoxelMaterialSet`: one `VoxelMaterialDef` per material id, with `albedo` and `normal`
  textures, colour, pattern, roughness, metallic, emission and hardness. `albedo` and `normal` take ordinary
  image files: the addon packs one `Texture2DArray` layer per material id and triplanar-projects them, so a
  game only assigns resources — no C++, no shader edit, no rebuild. The two colours are a tint ramp over the
  albedo, driven by the albedo's own luminance; set both to white to show a texture unmodified, and see
  `demo/textures/` plus `demo/materials.tres` for the working example. `pattern_scale` is tiles per metre. A
  material with no textures gets a flat grey albedo and a flat normal. The shader's `normal_strength`
  uniform scales the normal map if it reads too strong at a given tiling. Ids run to 32; a voxel carrying a
  higher id renders as the last slot, and a set with more defs than that reports an error. In a non-empty
  set an id without a def reads as entry 0; with no set, or an empty one, every id gets a zero-hardness grey
  default. Hardness 255 is unbreakable and an erase needs `power >= hardness`.
  `inner_material` (Bananza's InnerMaterial) is the id a dig turns this material into: every solid voxel
  within 2 cells of the cut takes it, so a crater shows the broken inside (grass → torn turf, rock → broken
  rock) while untouched ground keeps its outer look. -1 = stays itself. Chains advance one step per dig.
- `expose_inner_material` — on by default; turn it off around digs that author shapes (doors, windows) rather
  than destroy them, so they stay clean.
- `save_directory` — where edited chunks are written; empty keeps edits in memory only (see *Saving*).
- `material` — the terrain shader material (`voxel_terrain.gdshader`); the material set fills its uniforms. For a
  variant (other render modes, extra outputs), include `voxel_terrain.gdshaderinc` after your own
  `shader_type`/`render_mode` and optionally `#define VOXEL_FRAGMENT_HOOK` statements to run at the end of
  `fragment()`; `demo/cel/voxel_terrain_cel.gdshader` is the demo's cel-shaded one.
- `threads`, `lod1_distance`, `lod2_distance`, `collision_distance`, `collision_layer` — meshing threads
  (0 = cores − 2) and LOD/collision tuning.
- `far_levels` — endless worlds only: coarse far-field levels beyond the viewers' `view_distance`, default 6
  (≈ 11 km with the camera fallback; 0 = off; applies on `reset()`). Level k samples the generator at
  `cell_size · 2^(k+1)` and reaches `view_distance · 2^k`, so each level costs about the same and the view
  distance doubles per level (the nested-LOD scheme of voxy and Distant Horizons). A level hands an area to the
  finer one only once all of it is meshed, so streaming never shows holes; skirts hide the cracks where levels
  meet. Far terrain has no collision and is not saved: an edit is mirrored into the levels fine enough to show
  it, and lasts there until that far chunk unloads. Their vertical reach is `vertical_view_distance` plus two
  chunks rather than doubling, so from very high up the ground below is drawn coarse: raise the viewer's
  `vertical_view_distance` for flying games. Give the camera a `far` that reaches the horizon.

Changing `cell_size`, `bounds_size` or `generator` takes effect on the next `reset()`; `material_set`
applies immediately, to the hardness table and the shader uniforms.

Every `VoxelViewer` registers with the `VoxelWorld` nodes that share its `World3D`; together they decide
what is loaded, at which LOD, and with collision. With no viewer the active camera acts as one. In the
editor nothing streams and nothing is meshed.

```gdscript
var r := world.dig_sphere(pos, 1.6, 1)     # power; r.removed = {material: m³}, r.volume
world.build_sphere(pos, 1.6, 7)
world.smooth_sphere(pos, 2.4, 0.6, 1)
world.build_box(xf, half_extents, 7)       # sharp = true: exact edges and corners
world.dig_cylinder(xf, radius, half_height, 9)
var hit := world.raycast(from, dir, 14.0)  # {position, normal, material}; marches the voxels
```

`build_mesh(mesh, transform, material)` voxelizes any `Mesh` at the world's cell size when it is called
and builds the solid it encloses: load a `.glb` and stamp it in, no offline step. Shells must be closed
and consistently wound; overlapping ones (a canopy of leaf clusters) union. Parts thinner than about a
cell vanish, so scale small props up. The demo plants the anime-tree-rendering trees this way
(`VoxelUtil.plant_tree` in `demo/voxel_util.gd`, one call per mesh, wood before leaves); five trees take about 0.4 s.

### Tearing terrain off and fusing it back

`tear_sphere(center, radius, power)` cuts a rough ball out of the terrain and returns a `VoxelFragment`;
`tear_box(transform, half_extents, power)` cuts a box (half extents up to 8 m) for the cutting tools and flat
slabs. A fragment is a live voxel object, not a frozen mesh: its own voxels at the world's cell size, hardness
and inner materials, a mesh in its own frame centred on the centre of mass at tear time, and `get_volume()`,
`get_materials()` (shaped like an edit's `removed`), `get_center()` and `get_center_of_mass()`. Both return null
if the shape held almost nothing breakable. Put the mesh on any body with `get_fragment_material()`, which
keeps the texture on the moving mesh; the body is what places the piece, the mesh stays in the piece's frame.

`track_fragment(fragment, node)` hands the piece to the chemistry layer and follows that node from then on:
carving, burning and querying all map through the node's transform, so a piece works at any position and
rotation, also while welded inside a moving assembly. Carve it with the shapes the world takes:

```gdscript
var chunk := world.tear_sphere(hit.position, 2.0, 1)
world.track_fragment(chunk, body)
body.position = chunk.get_center()
mesh_instance.mesh = chunk.get_mesh()
mesh_instance.material_override = world.get_fragment_material()
chunk.update_body(body) # the hull while uncarved, its merged boxes after the first dig

var r := chunk.dig_sphere(hit.position, 1.6, 1) # same result dictionary as world.dig_sphere
chunk.dig_box(Transform3D(Basis(Vector3.UP, 1.2), at), Vector3(2, 1, 0.5), 1)
for f in world.get_fragments_in(bomb_box): # a bomb: the terrain and the loose pieces
	f.dig_sphere(bomb_at, 2.0, 2)
```

Coordinates are global. A dig returns `changed`, `removed` (per material id, m³), `volume` and `empty` (no
solid cell left); hardness and inner materials behave as on terrain. A tracked body's scale is ignored: the
piece is carved and placed by the node's position and rotation only, so scale the mesh, not the body. There is no
fragment build or smooth yet: welding is how players add. `fragment_changed(fragment, result)` fires once the new
mesh and its collision boxes are both ready, after an edit or after a chemistry batch with
`result["chemistry"] == true`. Call
`fragment.update_body(body)` there and set the body's mesh: it rewrites the body's shapes from the fragment in one
off-space pass, so no physics step sees the body half-rewritten. A piece welded into a tk_build assembly needs
`BondServer.refresh_parts(parts)` from the game after that, which re-copies the parts' shapes into the assembly.

After every removal the solid cells are grouped by face connectivity. The largest group stays; every other group
of 8 cells or more becomes a new `VoxelFragment` in the same frame, with its cells' chemistry; smaller groups are
deleted and counted in `removed`. `fragment_split(fragment, pieces)` hands the pieces over — put them on bodies at
the old transform. `world.fragments_touch(a, b)` is the contact test, so a game re-bonds each former neighbour to
whichever piece it still touches and drops the bonds the cut took away. A piece carved to nothing returns
`empty`, or emits `fragment_burned_out` when chemistry emptied it.

Collision is the mesh's convex hull until the first change, then greedy merged boxes over the solid samples
(`get_collision_boxes()`, boxes in the piece's frame), each open face at the surface: holes exact to one cell, 8 boxes for an 8×4×1 m wall with
a hole, 155 for a 4 m ball, about 30 µs to compute. Round pieces therefore get stepped collision under a smooth
mesh.

`merge_fragment(fragment, transform)` builds the live volume back into the terrain at any position and rotation,
keeping its materials and its cells' chemical state (it untracks the piece itself). `demo/voxel_grab.gd` is the
full carry, throw, carve, split and fuse loop; `demo/bomb.gd` carves the loose pieces a blast reaches;
`demo/voxel_tools.gd` carves whichever the crosshair hits.

### Weight, blows and blasts

`VoxelMaterialDef` also says what a body made of the material is like: `density` (kg/m³, default 600), `friction`
and `bounce`; `shatter_impulse` (N·s, 0 = never) and `shatter_radius`; `explosion_radius` (0 = none) and
`explosion_power`. A fragment adds them up over what it holds now: `get_mass()`, `get_friction()`, `get_bounce()`,
and `update_body(body, true)` hands them to a `RigidBody3D` with its centre of mass. `get_material(global_pos)` names
the id at a point, for footsteps and hit effects. Terrain chunks share one static body each, so terrain friction is
not per material: read the id under the feet with `raycast`.

- `world.impact(position, impulse)` and `fragment.impact(position, impulse)` are a blow: material whose
  `shatter_impulse` it reaches breaks away, connected and within `shatter_radius`. `shattered(position, material,
  volume, fragment)` follows (`fragment` null for terrain). Nothing calls them by itself: a game, or tk_build's
  `VoxelBridge`, reports the blows.
- `world.explode(center, radius, power = 1, heat = 800)` digs terrain and tracked pieces alike, leaves a moment of fire
  one and a half radii wide and emits `exploded(center, radius, result)`; pushing bodies is the game's.
- A cell of an explosive material that catches fire goes off when its `burn_duration` runs out: the cells of one drum
  as one blast, and the fire it leaves lights the next.
- `world.is_fragment_grounded(fragment)`: whether a piece touches the terrain's voxels, as `fragments_touch` does
  between pieces.

`demo/city_materials.tres` is a set that uses all of it: rubble, concrete, timber, steel, glass, ice, fuel and water.

What it does not do, all deliberate: a round piece's collision is stepped boxes under a smooth mesh; anchoring is
`BondServer`'s (tk_build's `VoxelBridge` joins the two); there is no networking — every
change to a piece goes through one per-fragment cell-change list, the single place a later sync would listen; a
piece released with `release_fragment` keeps its voxels and volume but loses its chemistry, so the game frees its
body itself; and a tracked piece's chemistry uses a compact flat grid over its own solid bounds (allocated only
while active, ~9 KB for a 2 m piece and freed at rest).

### Reacting to the world

`terrain_edited(aabb, result)` fires once per edit that changed something; `aabb` is the edited shape's
box in world space and `result` is the dictionary the edit method returned (`removed` per material id in
m³, `volume`, `changed`). `is_area_ready(aabb, need_collision = true)` is false until every chunk under
`aabb` (global) is loaded and meshed at its LOD, and, with `need_collision`, has a collision body unless
it has no surface — hold a spawn, a teleport or a test on it instead of guessing frame counts. It is
also false while there is no viewer and no camera, since nothing is streaming. Bodies only exist at LOD0,
so an area reaching past the collision radius (clamped to the LOD1 band) needs `need_collision = false`.

```gdscript
world.terrain_edited.connect(_on_terrain_edited)   # audio, AI, quests, debris
while not world.is_area_ready(AABB(spawn, Vector3(32, 32, 32))):
	await get_tree().process_frame
```

### Saving

Edited chunks are written to `save_directory` when they unload and on `save()`; freeing the world flushes
them first. The file header holds the format version, `cell_size` and the generator's class name, and a
mismatch is rejected with an error (the chunk falls back to the generator). Seed and other generator
settings are not checked: give each world or seed its own directory. `reset()` never deletes files.

## Chemistry

A chemistry layer beside physics: Jolt moves things, chemistry changes their state. Voxels heat up, get wet,
carry charge, catch fire, burn out, melt and freeze, and when a state crosses a material's threshold the
terrain changes through the normal edit path, so the result remeshes, collides, saves and fires
`terrain_edited` (`"chemistry": true`) like any dig. It follows Breath of the Wild's three rules: elements
change materials, elements change each other, materials never change each other directly.

Where it runs: only solid and water voxels inside a `VoxelViewer`'s `chemistry_distance` (default 20 m), on a worker
thread at `chemistry_rate` (default 10 Hz, clamped to 60), assisted during a tick by a small pool of up to
`min(3, cores / 2)` helper threads (`0` on 2 cores or fewer, with canonical merging so results are bit-identical
regardless of thread count). Ticks wait on a deadline (`wait_until`) so work under a period does not stretch the
cadence and late ticks never queue catch-up bursts; each tick advances by the real elapsed time since the previous
tick, clamped to `[0, 2 / chemistry_rate]` (`0.2 s` at `10 Hz`) and reported as `get_stats().chem_dt`. Per-cell
state is a float deviation from rest for each field, so a world with nothing going on stores nothing and costs
nothing. The main thread never waits on a tick: it posts elements, takes the previous tick's snapshot, gathers the
snapshot's transitions every 0.25 s and applies that batch a bounded slice per frame (one `terrain_edited` per
batch). Its chunk version bumps are queued too: at most 8 chunks a frame, and a burning chunk waits 0.5 s
between chemistry remeshes, so the batch's remesh and collision rebuild do not land together. The shader's state
cube is filled and uploaded at 2 Hz (and at once on a new generation, cube origin/size change, or when zones
empty); `get_chemistry` still reads the latest 10 Hz snapshot. Moving away pauses a fire in place and coming
back resumes it; an unloaded chunk drops its state, the burned terrain stays. Only the terrain edits persist.

v1 fields and rules live in `addons/dk_voxel/src/core/chemistry/rules/`: **temperature** (conducts by
`thermal_conductivity` and `heat_capacity`, relaxes to rest), **wetness** (dries, faster when hot; hot cells
spend heat drying first), **burn** and **fire_strength** (a burning cell radiates heat to its 18 `d² <= 2`
neighbours plus one extra climb cell `up_cell` chosen from `3 <= d² <= 6` closest to world up in that grid's
frame — `(0, 2, 0)` when upright — and passes on its fire strength, so fire on tilted pieces and rotated worlds
climbs toward global up; the strength budget is what stops a grass fire on its own), **charge** (a fast
wavefront through conductive or wet cells, heating them by resistivity) and **phase** (melt and freeze
thresholds). Materials that name no chemistry (every default) behave exactly as before.

The chemistry properties are on each `VoxelMaterialDef`, in the Chemistry inspector group. Thresholds start
off and switch on when set:

- `heat_capacity` (default 1), `thermal_conductivity` (0), `electrical_resistivity` (-1 = insulator).
- `rest_temperature` (unset = the world's `ambient_temperature`; put it below 0 and ice sits in a warm world).
- `ignition_temperature` (unset = never burns), `burn_duration` (s), `burn_temperature`, `fire_spread`
  (0..1, the share passed to the next cell: wood ≈ 1, grass a little less), `burnt_material` (-1 = removed).
- `melt_temperature` + `melted_material`, `freeze_temperature` + `frozen_material` (a target of -1 removes).

### Elements

An element is a short-lived shape that pulls every solid cell it covers towards its values (field name ->
target) at `rate` per second: the game's fire arrow, rain, frost or lightning. The id comes back at once.

```gdscript
var fire := world.add_element_sphere(hit, 0.6, {temperature = 600.0, fire_strength = 1.0}, 3.0)
world.add_element_box(xf, Vector3(20, 1, 20), {wetness = 1.0}, 5.0)   # rain over an area
world.add_element_sphere(hit, 1.5, {charge = 1.0}, 0.2)              # a lightning strike
world.move_element(fire, new_xf)
world.remove_element(fire)
```

`get_chemistry(pos)` returns the fields at a point (`temperature` absolute, `wetness`, `charge`,
`fire_strength`, `burning`), for gameplay such as damage near fire or a charged-metal puzzle.
`fire_strength` is the strength while burning; a non-burning cell that holds an offer reads 0.
`get_burning_points(aabb, max_points = 256)` is a sparse sample of burning cell centres for flames and
smoke, as `demo/voxel_flames.gd` uses it. `chemistry_enabled` turns the layer off; `ambient_temperature`,
`chemistry_rate` and `charge_speed` tune the world, and `VoxelViewer.chemistry_distance` its reach.

### Fragments

A torn piece is chemistry of its own: one compact bounded flat-array `Sim` over the piece's own solid bounds,
allocated only while active (~9 KB for a 2 m piece, freed at rest), so every cell of it heats, wets, burns,
carries charge and crosses phase thresholds with the same rule files the terrain uses. Elements are clamped to
the piece's bounds and each stepped piece rotates world up into its own frame once a tick so fire climbs toward
global up at any tilt. `track_fragment(fragment, node)` is all it takes; `untrack_fragment` (or freeing the node)
stops it, and `release_fragment(fragment)` despawns a piece: it untracks it and drops its chemistry, so its fire
stops and `get_stats()` no longer counts it. A piece outside every viewer's `chemistry_distance` or at rest has
none of its cells stepped, and zones, elements, water hooks and `up_cell` are prepared only for stepped pieces
(cached solid bounds and `BoxGrid` handle resting checks; see `benchmarks/README.md` for measurements).

Heat, fire and charge cross between touching pieces and between pieces and terrain: flush faces couple at any
relative rotation or grid offset, and surfaces one cell (0.5 m) apart never conduct. Touching-cell contact lists
are cached per pair until a piece or touched terrain chunk changes or any corner shifts more than 5 mm from when
the list was built; every body gathers its own contacts in parallel on the helper pool, in an order that depends only on
where the bodies are. What crosses is declared in the rule
files with `DKV_CHEM_CONTACT`, so a piece dropped in a fire heats up, a burning one lights the grass it lands on,
and a charge front runs across a welded mast. The world's cell cap covers terrain and pieces together.

Queries: `get_temperature()`, `get_wetness()` and `get_charge()` are solid-cell means computed on the chemistry
thread per snapshot (with one rest fill when a piece goes quiet) and `is_burning()` is true while any cell
burns; changed poses are published in one batched call per frame. `get_chemistry(global_pos)` gives the fields at
a point, with the same keys as `world.get_chemistry`; `get_burning_points` includes fragment cells. A fragment
draws its own state through per-vertex data (the mesh's `CUSTOM0`, refreshed at 2 Hz within a 0.5 ms per-frame
budget, oldest first), which the `VOXEL_FRAGMENT` shader variant reads. Every query covers every viewer's zone,
so a host serving four players answers correctly around each of them; only the shader's state cube follows the
viewer nearest the camera.

```gdscript
world.track_fragment(chunk, body)
chunk.update_body(body)
print(chunk.get_chemistry(flame_tip), chunk.is_burning())
# later: world.merge_fragment(chunk, body.global_transform)   # it untracks the piece itself
```

`merge_fragment` writes the piece's live per-cell state into the cells it builds, so a burning chunk fused into a
wall keeps burning there. A burning piece loses cells one by one and emits `fragment_burned_out` when the last
one is gone — the game frees the body then. `flood_height` (a global y, NaN = none, the default) and terrain
water soak every stirred cell below `flood_height` or inside water — preventing ignition (`wetness >= 0.3`) and
putting out burning cells (`wetness > 0.5`), pieces included even when the material set has no `liquid` def and on
moved/rotated worlds or scaled bodies. The lookup hook is attached only to pieces whose world box reaches the
flood plane or a terrain chunk holding water, so dry pieces pay no check; resting submerged terrain or pieces
remain un-stirred and cost nothing. The demo's keys 7/8/9/0 are fire, frost, splash and lightning, and
`demo/materials.tres` has the demo's chemistry values.

### Adding a state

A state and its rules are one C++ file in `src/core/chemistry/rules/`, named with a numeric prefix. The
build globs that folder, scans each file for the macros and generates `build/gen/chem_registry.gen.{h,cpp}`,
so no shared registry is edited. Rules run in file-name order (rename a file to reorder them); fields are
indexed in the same order, by appearance within a file.

```cpp
// src/core/chemistry/rules/60_wind.cpp
#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/chemistry/sim.h"

using namespace dkv::chem;

DKV_CHEM_FIELD(wind, 0.2f, 0.01f, nullptr, nullptr); // relax/s, epsilon, rest fn, conductance fn

DKV_CHEM_RULE(wind) {
	sim.each_active([&](Sim::Cell &c) {
		if (c.v[F_wind] > 1.0f) c.v[F_wind] = 1.0f; // read deviations c.v[F_*], write through sim
	});
}
```

A rule sees only active cells inside a viewer's zone and writes through `sim` (`sim.activate`, `sim.set_absolute`,
`sim.transition`); `chem.h` defines `MaterialProps` and `FieldDef`, `sim.h` the cell API. The field's name is
what an element's `values` dictionary takes, so `world.add_element_sphere(p, 2.0, {wind = 1.0}, 5.0)` works
with no API change. A state that needs per-material data also adds that property to `VoxelMaterialDef` (the
single place a material is described), to `chem::MaterialProps` and to `apply_chem_props` (which copies one
to the other); the demo's values are examples.

What crosses between touching grids — terrain to terrain, piece to piece, piece to terrain — is declared in the
same files with a third macro, so a new state couples across contacts without touching the contact pass:

```cpp
// from src/core/chemistry/rules/10_temperature.cpp
static void temperature_pair(const ContactCell &from, const ContactCell &to, ContactOut &out, float dt) {
	const float k = std::min(from.p.thermal_conductivity, to.p.thermal_conductivity) * dt;
	out.pull(F_temperature, from.v ? from.v[F_temperature] : 0.0f, std::min(k, to.p.heat_capacity / 6) / to.p.heat_capacity);
}

DKV_CHEM_CONTACT(temperature, 1, temperature_pair, nullptr); // field, passes, pair fn, after fn[, source fn]
```

The pair function reads both cells' old values and writes only through `out`, so the exchange is symmetric and
does not depend on which grid the pass walked first. `passes` runs it again in one tick (charge uses 4 so a front
crosses several joints per tick); `after` runs once per receiving grid after its writes (charge sweeps the
front there). A `source` function, if given, says whether a cell can give anything at all: with none anywhere, the
field's passes are skipped (no charge in the world costs no charge pass). The build's generator collects all three macros; nothing else is edited.

### BotW evidence

From the decompilation (`zeldaret/botw`, `src/KingSystem/Chemical/chmSystemConfig.h`) and the GDC 2017 talk:

| BotW | Here |
|---|---|
| Three rules: elements change materials, elements change each other, materials never change each other directly. | Same. Materials act only through elements/heat; a material transition is the final edit. |
| Material table: `heat_capacity`, `thermal_conductivity`, `electrical_resistivity`, `electrical_capacitance`, `fire_proof_level`, `ignition_point`, `burn_speed`, `wetting_amount`. | `heat_capacity`, `thermal_conductivity`, `electrical_resistivity`, `ignition_temperature`, `burn_duration`/`burn_temperature`, `fire_spread`, plus melt/freeze targets on `VoxelMaterialDef`. No capacitance, fire-proof level or per-material wetting rate. |
| Response elements (`burn_res_element_name`, `water_res_element_name`, …): a burning material emits an element that affects neighbours. | A burning cell radiates heat into neighbours and passes on `fire_strength`; no element entity is spawned. |
| Element table: `temperature`, `wetting_rate`, `electric_charge`, `wind_speed`, `fire_level`, `moisture`, `life_frames`; short-lived things in space. | `Element`: a sphere or box, a target per field, a rate and a lifetime. No wind. |
| World rates: `evaporation_speed_rate`, `heat_transfer_speed_rate`, `burn_speed_rate`, ice melt ratios. | `ambient_temperature`, `chemistry_rate`, `charge_speed` and each field's relax rate; `fire_spread` per material. |
| Far-object path (`updateChemicalFarObj`): chemistry does not run at full rate everywhere. | Only inside `chemistry_distance`; far levels and unloaded chunks never step. |
| Actor shapes name a material by `res_type_id`. | Voxels already carry a material id; a fragment uses its dominant material. |

## Water

Placed water that stands where it is put: it does not flow, spread or refill. A material def with
`liquid = true` is the set's water (at most one per set, and its id below 128); building with that id places
water, digging drains it, and it saves and streams like any edit. Far levels are generator-only, so placed water
shows within `view_distance`; generated water shows in the far levels too.

- **The liquid flag.** A water voxel is an air voxel with bit 7 of its material byte set: `{d < 128, m | 0x80}`.
  The low 7 bits keep the material the air voxel already had, so the terrain mesh, its material blend, its
  collision and its chemistry are byte-for-byte the same with or without water, and after draining it. This is
  why material ids stop at 127 (a set with a liquid def at 128 or above reports an error; the shader's 32 slots
  are the tighter limit today). Saves are unchanged.
- **Generated water.** A `VoxelGenerator` places water by writing `{d < 128, m | 0x80}` into air voxels, with `m`
  the material that air voxel would have had. The voxel carries only the bit; which material is water comes from
  the set's liquid def. Nothing else changes: no format, mesher or shader setting.
- **Ghost water.** It has no collision: bodies, the player and physics rays pass through it, and it holds nothing
  up. No swimming or buoyancy. The surface casts no shadow.
- **Dry holes.** Every erase (dig, tear, chemistry removal) leaves air, under and beside water too. Dig a lake bed
  from above and you get a dry pit with walls of water around it. Building a solid into water replaces it.
- `water_material` — the surface shader (`water/voxel_water.gdshader`, the demo's `demo/water_material.tres`):
  depth clarity, multi-scale parallax waves, refraction, screen-space reflections with a sky fallback, a sun
  highlight and caustics. It reads `scene_color_tex`, a copy of the opaque image made by a
  `VoxelSceneColorEffect` at `PRE_TRANSPARENT` (put it in the Compositor after any look pass; a look pass can write
  the copy itself through `provide_copy()`, as the demo's `CelEffect` does). Without the copy it falls back to
  plain alpha blending.
- `raycast(origin, dir, max, hit_liquid := false)` — with `hit_liquid` the ray stops at the first water voxel
  (the demo's dig and build tools use it, so you can drain water at its surface and build on it). By default rays
  pass through water.
- `is_in_liquid(point)`, `get_liquid_level(point)` — whether a point is in water, and the y of that water's surface
  (NaN out of water).
- `VoxelUnderwater` (`water/voxel_underwater.gd`) — a node for the view from under the surface: while the active
  camera is in water it switches the Environment's fog to water fog (restored exactly on leaving), enables a
  `VoxelUnderwaterEffect` (tint, screen wobble, caustics on the ground, after the transparent pass; put it last in
  the Compositor) and, when the water material uses `voxel_water.gdshader`, swaps it to the unshaded variant
  (`voxel_water_under.gdshader`: from below the surface has nothing lit, and the lit pass costs ~1.7 ms). The swap
  changes the material resource itself, shared wherever it is used; it is undone on leaving the water, leaving the
  tree or disabling the node. `is_underwater` and `underwater_changed` report it.
- **Chemistry.** Water voxels hold chemical state too. Water freezes into its `frozen_material` (a filled solid
  voxel), and a material whose `melted_material` is the water id melts into water standing where it was. Solid cells
  touching water are soaked, so fire dies at the shoreline; a burning fragment dropped in water goes out. The demo
  freezes its pond with frost and melts the ice back with fire (`--shot`'s `_frozen` and `_melted` views).
- **Limits.**
  - `VoxelSceneColorEffect.material` is set at export: replacing `world.water_material` at runtime needs the
    effect's `material` set to the new one too (else the new material gets no `scene_color_tex`, and the copy
    follows the old one's `water_in_view`).
  - The scene copy and the underwater effect keep one texture each, rebuilt when the viewport size changes: one 3D
    viewport only.
  - Both assume an rgba16f colour buffer and no MSAA.
  - `raycast(..., hit_liquid = true)` started inside water returns the origin.
  - A submerged plateau more than 4 samples from the wall at the waterline can leave a hole in the surface (the
    mesher's shelf reach). Placed ponds are fine; a lake generator needs a mesher fix first.

```gdscript
world.build_sphere(pos, 3.0, WATER)                    # fills air only; never replaces terrain
var hit := world.raycast(from, dir, 14.0, true)        # stops at the water surface
if world.is_in_liquid(camera.global_position):
	var level := world.get_liquid_level(camera.global_position)
```

## Hand-made levels from Blender

Built the way Donkey Kong Bananza builds its stages: artist meshes are voxelized offline into
signed-distance grids, one per part, and a level is an ordered list of operations on those parts. Paste
adds a part and overwrites the material inside it. Erase carves the part out. Paint recolours solid voxels
inside the part without changing the shape, like Bananza's `VoxelMaterialChangeArea`.

1. Model the level in Blender, one closed mesh per part. Optional object custom properties: `dk_op`
   (`paste` / `erase` / `paint`), `dk_priority` (lowest applies first; ties go by name), `dk_material`
   (material id; otherwise the first material slot's `dk_material` property is used), and `dk_skip`. An
   object named `Spawn` marks the start point.
2. Export: `blender -b level.blend --python addons/dk_voxel/tools/blender/dkv_export.py -- level.dkvl --cell 0.5`.
   Blender's Z-up axes become Godot's Y-up, and the level is shifted so it starts at the origin.
3. In Godot: `LevelTerrainGenerator` with `level_path`, plus a bounded `VoxelWorld` of
   `ceil(get_level_size() / (16 * cell_size))` chunks. The file is read again on every `reset()`.

`demo/levels/src/build_mini_level.py` builds the demo's `mini_level.blend` from script: a floating island,
a peak with a tunnel and gold veins, a hollow tower, and a crater ringed by crystals. The format is
documented in `src/terrain/level_terrain.h`. When exporting a game, add `*.dkvl` to the export preset's
non-resource include filter.

## Writing a generator for your game

Generators are C++: they run on worker threads and must not touch Godot. Compile the addon's sources into
your game's own GDExtension (do not enable the addon's `dk_voxel.gdextension` as well — your library
replaces it).

1. Add the addon next to your project as a submodule, so the version is pinned:

   ```sh
   git submodule add <addon-repo-url> addons/dk_voxel
   ```

2. Pull the addon's source list into your `SConstruct`, after godot-cpp has set up `env`:

   ```python
   dk_sources, dk_include, chem_sources = SConscript("addons/dk_voxel/SConscript", {"env": env})
   env.Append(CPPPATH=[dk_include])
   chem_nodes = [File("addons/dk_voxel/" + s) for s in chem_sources]
   env.SharedLibrary("bin/mygame", source=dk_sources + chem_nodes + env.Glob("src/*.cpp"))
   ```

   `chem_sources` are paths relative to `addons/dk_voxel/`, not SCons nodes, so map them onto the
   addon's directory as above before passing them to `SharedLibrary`.

   `dk_sources` are the addon's library `.cpp` files (`selftest.cpp` is a host-side test and is not in
   the list): they compile with your `env` and flags, and their objects land in
   `addons/dk_voxel/build/obj`. `dk_include` is the addon's `src/`, and headers are included by folder:
   - `core/` is what every game reuses unchanged. The Godot node and its parts are `core/voxel_world.h`,
     `core/voxel_resources.h` (`VoxelGenerator`, `VoxelViewer`), `core/voxel_materials.h`
     (`VoxelMaterialDef`, `VoxelMaterialSet`) and `core/register_types.h`. The Godot-free engine is
     `core/voxel_generator.h`, `core/voxel_volume.h`, `core/voxel_types.h` and `core/noise.h`, the only
     files the host-side self-test compiles.
   - `terrain/` holds the shipped generation profiles: `demo_terrain.*` (procedural), `level_terrain.*`
     (Blender levels), and their resources in `terrain_resources.h`. Your own generators belong beside
     them, or in your game's tree.

   The addon's own entry point (`src/entry.cpp`, which
   defines `dk_voxel_library_init`) is deliberately not in the list: your game's library supplies its own
   entry symbol.

3. Subclass `VoxelGenerator` (Godot-facing) and return your `dkv::Generator` from `create_generator()`.
   The core generator runs on worker threads, so it must be `const`, thread-safe and deterministic in its
   settings and block origin — an unloaded chunk is regenerated exactly. A flat world, solid below y = 0:

   ```cpp
   #include "core/voxel_resources.h"

   struct Flat : dkv::Generator {
   	void generate_block(const int origin[3], float, dkv::Voxel out[512]) const override {
   		for (int z = 0; z < 8; z++)
   			for (int y = 0; y < 8; y++)
   				for (int x = 0; x < 8; x++)
   					out[(z << 6) | (y << 3) | x] =
   						origin[1] + y < 0 ? dkv::Voxel{255, 3} : dkv::Voxel{0, 0};
   	}
   };

   class FlatGenerator : public VoxelGenerator {
   	GDCLASS(FlatGenerator, VoxelGenerator)
   public:
   	std::shared_ptr<const dkv::Generator> create_generator() const override { return std::make_shared<Flat>(); }
   protected:
   	static void _bind_methods() {}
   };
   ```

   `origin` is the 8³ block's origin in cell coordinates; density 0 is air, 255 is solid, and the second
   byte is the material id. Then `world.generator = FlatGenerator.new()`, as for any resource.

   Two things in the addon are there to be copied rather than inherited: `core/noise.h` gives you `hash3`,
   `noise3`, `fbm` and a `ColumnCache` keyed on the settings and the column origin, so a per-block heightmap
   cache is correct no matter what order the engine fills blocks in; and `terrain/demo_terrain.cpp` shows a full
   generator written rule by rule — height, overhangs, caves, surface layers, ore — with every constant named
   at the top of the file. Its material ids are `dkv::DemoMaterial` in `terrain/demo_terrain.h`, in the same order as
   the demo's `MATERIALS` array.

4. Register the addon's classes and yours from your module initializer:

   ```cpp
   #include "core/register_types.h"
   #include "terrain/terrain_resources.h" // only if you use the shipped profiles
   #include <godot_cpp/godot.hpp>

   using namespace godot;

   static void init(ModuleInitializationLevel level) {
   	if (level != MODULE_INITIALIZATION_LEVEL_SCENE) return;
   	dk_voxel_register_types();
   	dk_voxel_register_terrain(); // DemoTerrainGenerator, LevelTerrainGenerator
   	GDREGISTER_CLASS(FlatGenerator);
   }
   ```

   Then `obj.register_initializer(init)` in your `*_library_init`, as in the addon's `src/entry.cpp`.

## What the game does, and how it was established

Target: the Switch executable (`exefs/main`, decompressed and decompiled function by function with
Ghidra) and the `Voxel/` asset tree. **Observed** means read directly from data or decompiled code;
**inferred** means the evidence points there but the code path was not read end to end.

| | Finding | Evidence |
|---|---|---|
| Storage | Density grid, `VolumeType: "Sdf"`, in 8³-voxel blocks behind a one-bit-per-block header; each block is its own zstd frame. 8 bytes per voxel at runtime: u8 density (surface at 127.5, full range within about ±1 cell), two material ids, a blend weight. | Observed: `vhead.bin` / `vbody.bin` parsed for two stage parts; pool `VoxelSceneRawDataUnitHeap` has 0x1000-byte units. |
| Hermite data | A parallel grid, 9 bytes per cell = 3 edges × 3 bytes: `[t (7 bits) \| sign]`, `nx`, `ny`. `t = ((b0 >> 1) - 1) / 126`, `nz = ±sqrt(1 - nx² - ny²)`. Absent entries (`b0 < 2`) fall back to linear interpolation of the density and its gradient. Optional per part (`EnableHermite`). | Observed: `ehead.bin` / `ebody.bin`, 0x1200-byte units, decoder in the leaf builder at `0x16fc0`. |
| Vertex placement | One vertex per surface cell from a quadric error function over the cell's crossing edges: 3×3 `AᵀA` diagonalised with Jacobi rotations (5 sweeps, 0.001 off-diagonal cut-off), eigenvalues under 0.1 dropped, solved about the mass point, clamped 0.05 inside the cell. | Observed: `0x16fc0`. |
| Meshing | Dual contouring over an octree (`VoxelSceneOctreeNodeUnit`, 0x70-byte nodes): recursive cell / face / edge procedures emit quads between the four cells around each sign-changing edge. No marching-cubes or Transvoxel tables exist in the binary. | Observed: `0x1590`, `0xb9c0`, `0xbf90`, `0xdd40`; table search over the whole image. |
| LOD | Three levels per 16³-cell chunk, picked by camera distance with ±8-cell hysteresis. A level is an error threshold: an octree node whose stored QEF error is under it is treated as a leaf. `Lod1Dist/Lod2Dist` and `Lod1Value/Lod2Value` in `VoxelMeshLodParam` are those distances and thresholds. | Observed: worker at `0x20`, traversal at `0x1590`, the `.bgyml` params. |
| Materials | Per quad, the two heaviest materials among its vertices are kept and each vertex gets a blend byte. Vertex weights are trilinear corner weights × corner density. | Observed: `0x4180`, tail of `0x16fc0`. |
| Threading | `VoxelDisplayMeshUpdater%d` workers pull (chunk, priority) jobs from two queues; `VoxelGridWriterThread%d` ×2 apply edits. A chunk carries separate "geometry" and "display" dirty flags and is meshed at full detail first. | Observed: `0x20`, `0xe78`, `0x743ae8`. |
| Shading | Triplanar albedo + packed normal textures per material, texture bombing, rim light, depth-based wetness, baked field AO. | Observed in material and parameter files only; shaders not decompiled. |
| Collision | A custom voxel-mesh shape inside the physics engine with its own shape-cast and closest-point routines (`convexVoxelMeshShapeCast`, …). | Inferred from registration strings at `0x3f6420`. |
| GPU step | Compute shaders `alVoxelCreateVertex` (option `ENABLE_SKINNING`) and `alVoxelCreateIndex` (`INDEX_TYPE`) build the final buffers. | Inferred from the lookup at `0x743a00`; shader bodies unknown. |

Tearing terrain off, from the `FragmentThrowObj` actor pack, its `VoxelPartsType` and the player's material
interaction table. **Observed:** the carried piece is its own voxel actor ("voxel to throw"), a 16 × 16 × 16 m part
that starts empty (`InitShapeType: None`) and is flagged `IsRuntimeBuiltVoxelParts`, with a CPU display mesh, its
own material set and collider. The grab has start, pull and end stages on floors and walls (`GrabGround`,
`GrabAttackGround`, `GrabEndGround`; `PunchGrab*`) with a "pull crack" sound, and a thrown piece has a
`FragmentBreak` reaction. **Inferred:** terrain voxels are copied into that empty part. **Not found:** the code that
selects the torn shape, and any path that fuses a thrown piece back into the field. The fuse here is this
engine's own design.

Still unknown: voxel bytes 4–7, the exact collapse penalties (constants 100 / 5000 / 10000 in the
octree builder at `0x130a0`), and how seams between chunks of different LOD are closed.

## Frame budget: how the game holds 60 fps, and what this engine took from it

Target: 1080p at 60 fps, p99 frame time, while walking, digging, bombing and flying. Measured on an M1
(roughly Switch 2 class) with `benchmarks/bench_render.gd`, whose `play` phase walks while digging at the
tools' rate and bombing every 1.5 s, then sprints in fly mode.

Evidence is from the same targets as above plus the shipped RSDB tables and the rodata strings of
`exefs/main`. The runtime log of the PC port in the same folder describes the port's host layer, not the
game, and is not used as evidence for the game.

| Game technique | Evidence | Here |
|---|---|---|
| Display meshes come from fixed unit heaps sized per stage, never per-upload allocation. | Observed: `VoxelDisplayMeshUnitHeap`, `VoxelDisplayMeshAttrHeap`, `VoxelScene*UnitHeap` strings; `RSDB/VoxelHeapSize` rows per stage (e.g. ForestLevelStage heap 2000, octree 420, Hermite 340, raw 410). | Chunk meshes and instances are pooled by capacity and rewritten in place (`mesh_surface_update_*_region`); `mesh_add_surface_from_arrays` used to stall 1–8 ms at random. |
| Mesh building and edit writing run on their own threads (`VoxelDisplayMeshUpdater%d`, `VoxelGridWriterThread%d`, `VOXEL_DependencyWorker`). | Observed: thread names. | Workers run at low priority (macOS QoS utility): at default priority six of them took cores from the main and render threads and caused most streaming hitches. |
| Per-frame work is capped (`MaxModelClusterOpCellsPerFrame`, `MaxModelClusterOpsPerFrame`). | Observed: parameter names. | The LOD/visibility scan over every chunk is time-sliced (1 ms a frame); edits and newly meshable chunks are rescanned directly; streaming only walks the slab a viewer moved into; collision shapes build nearest-first within 2 ms a frame. |
| Collision is a custom voxel-mesh shape, not a rebuilt triangle tree. | Inferred: `convexVoxelMeshShapeCast` and siblings. | Not possible through Godot's physics server; Jolt trimeshes (~1.2 ms each) are budgeted instead, and an edit remeshes only chunks that read a voxel it wrote (the old range covered 2×2×2 chunks for most digs). |
| Voxel meshes have three LOD levels by distance and error (`VoxelMeshLodParam`: `Lod1Dist 300 / Lod2Dist 700`, `Lod1Value` / `Lod2Value`). | Observed: the `.bgyml` params. | Far-field chunks now mesh with the collapse LOD as well (−21 % triangles in the procedural profile). |
| Dynamic resolution with upscaling (`NdsrUpscaleMinRate` / `NdsrUpscaleMaxRate`, `IsUseSuperResolution`), SMAA as the AA (`SMAA_For_NDSR`). | Observed: parameter names and the library version string. | `demo/dynamic_resolution.gd` (FSR 1, 0.7–1.0) and SMAA instead of TAA. |
| Half- and quarter-resolution effect buffers (`HalfDepth`, `IsQuarter%d`, `BloomBufferBaseScale`, `RaymarchFog_UpScale`). | Observed: names. | The leaf jump flood runs on a half-resolution grid. |
| Baked AO for the voxel field (`VoxelFieldAO`, `WorldAoDrawer`); no screen-space GI found. | Observed: names; a search for SSGI/SSIL-like names found none. | SSIL is off in the demo; the mesher's per-vertex AO stays. |
| Shaders and pipelines are ready before play. | Not examined in the game (console builds ship compiled shaders). | `VoxelUtil.prewarm` draws debris and bomb materials once while the spawn streams in. |

What changed on the GPU side, at 1080p in the procedural view the benchmark calls `view0` (ms saved):
the leaf jump flood (8.2 → 0.9: 4 bytes a pixel instead of 16, half-resolution cells), cel + outline as one
compute pass on the colour buffer instead of two full-screen quads with `hint_screen_texture`, whose blurred
mip chain cost ~2.7, SMAA instead of TAA (3), SSIL off (3.2), a 4096 shadow atlas (1.4, same look), and
triplanar terrain sampling that skips projections under 2 % weight and the unused side of a material blend
(~2).

## Where this engine differs

- Voxels are 2 bytes (density, material); blends are derived per vertex rather than authored.
- LOD collapse runs per chunk. Cells on a chunk's +faces never collapse, which is what keeps seams
  watertight for any mix of LODs but caps the saving at roughly half the triangles.
- A normal-cone test stands in for the game's topology penalties when collapsing.
- Collision is the LOD0 mesh as a Jolt trimesh per chunk, near the camera only, rebuilt within a frame
  budget: for a few frames after an edit, physics sees the previous surface.
- Surface patterns come from one seamless 3D noise texture instead of authored triplanar sets.
- The world is good to about 8 km from the origin. Stock single-precision Godot jitters the camera, the
  player and physics further out whatever the voxel code does. Mesh and collision vertices are relative to
  the chunk origin and core voxel coordinates are `int32`, so the upgrade path is a `precision=double`
  build of Godot and godot-cpp and nothing else. Origin shifting was considered and rejected: every game
  would have to cooperate with it.
