# dk_voxel chemistry — design

## Intent

A chemistry layer beside physics, modelled on Breath of the Wild: Jolt moves things, chemistry changes their
state. Voxels heat up, get wet, carry charge, catch fire, burn out, melt and (later) freeze, and when a state
crosses a material's threshold the terrain itself changes: burnt-out wood is gone, melted ice is gone, burnt
grass becomes soil. The user wants the architecture to make new states cheap to add.

It acts on two things only: **terrain voxels** and **torn fragments** (`VoxelFragment`). It runs only **very
close to the viewers** (today only the player).

## What BotW does, and what this takes from it

From the GDC 2017 talk (Dohta): three rules: elements change materials, elements change each other,
materials never change each other directly. Physics is a "movement calculator", chemistry a "state
calculator", and the rules are deliberate lies that read well, not real chemistry.

From the decompilation (`zeldaret/botw`, `src/KingSystem/Chemical/chmSystemConfig.h`), three tables:

- **Material**: `heat_capacity`, `thermal_conductivity`, `electrical_resistivity`, `electrical_capacitance`,
  `fire_proof_level`, `ignition_point`, `burn_speed`, `wetting_amount`, and *response elements*
  (`burn_res_element_name`, `water_res_element_name`, `electricity_res_element_name`, …): a burning material
  emits an element, and the element affects neighbours. That is how rule 3 holds while fire spreads.
- **Element**: `temperature`, `wetting_rate`, `electric_charge`, `wind_speed`, `fire_level`, `moisture`,
  `life_frames`. Short-lived things in space.
- **World**: global rates (`evaporation_speed_rate`, `heat_transfer_speed_rate`, `burn_speed_rate`, ice melt
  ratios). Each actor shape names its material by id (`res_type_id`), as voxels already do. There is a far-object
  path (`updateChemicalFarObj`): chemistry does not run at full rate everywhere.

Taken here: material properties as data on the material; elements as short-lived shapes that the game places;
burning cells heat their neighbours rather than igniting them; "electrical resistance" is a **material
property**, and the state that changes is **charge**.

## Goals

1. Per-voxel chemical state near viewers: temperature, wetness, charge, burning.
2. Thresholds reshape terrain through the normal edit path: removed (burnt out, melted) or turned into another
   material (grass → soil). Saved, remeshed, collided and signalled like any edit.
3. Game-placed **elements** (fire arrow, bomb heat, frost, rain, lightning) as shapes with values and a lifetime.
4. Torn fragments take part as **one object each**: they heat up, catch fire, ignite terrain where they are, and
   when they burn out they vanish at once, from full size to nothing (no shrinking, no mesh rebuild).
5. Wet, hot, burning and charged terrain show in the terrain shader without remeshing.
6. **Adding a state means adding files to the rules folder.** The build generates the registry, and no shared
   file is edited.

## Non-goals

- Fluid simulation, water flow, gas, smoke, air (only solid voxels hold state). Water→ice freezing is designed
  for (a generic "below T becomes X" transition) but water itself is a later project.
- Chemistry on the player or other bodies. The game can query state at a point and decide what that means.
- Wind as an element (BotW has it; it is mostly physics). Add when a game needs it.
- Saving transient state (heat, wetness, charge, burning). Only terrain changes persist, through edits.
- Climate zones, weather, day/night temperature. One world ambient temperature.
- Chemistry at a distance, in far-field levels, or on unloaded chunks.
- GPU simulation (considered, see Approaches).
- A rule scripting language or plugin API for games. Rules are C++ in the addon; games already compile the
  addon's sources.

## Anti-goals (a failure even if it works)

- Losing the 1080p 60 fps p99 on the M1 (`benchmarks/bench_render.gd`), including with a fire burning through a
  grove of trees next to the player.
- Remeshing a chunk because a voxel got wet or warm. Only shape and material changes remesh.
- A state change touching terrain outside the viewers' chemistry distance.
- Breaking the voxel format (2 bytes per voxel), save compatibility, mesher seams, `selftest` or
  `tests/run_tests.gd`.
- A new state that needs edits scattered across many files.
- The main thread waiting on a chemistry tick.

## Constraints

- Godot 4.7, godot-cpp, C++17, Jolt, as today. The chemistry core is Godot-free like `Volume`, so `selftest`
  covers it.
- Edits are main-thread calls. Workers read voxels under the Volume's shared lock (as meshing does).
- Chunk = 16³ cells. The terrain shader holds 32 material slots; the demo uses about 19.
- Fragments are GDScript-owned bodies (`demo/voxel_grab.gd`); the engine does not know where they are unless told.

## Approaches considered

- **A. Per-voxel state fields with a sparse active set (chosen).** Each state is a field stored per solid voxel,
  only in chunks near viewers that have something going on. A fixed-rate tick on a worker updates only active
  cells (off their resting value): conduction to neighbours by material property, relaxation to rest, then
  rules. Threshold crossings become batched edits on the main thread. Elements are sources that write into the
  cells they overlap each tick. Cost scales with what is burning or wet, not with what is loaded; conduction and
  resistivity fall out of the neighbour step; a new state is a field plus a rule. The user picked this.
- B. BotW's own model: elements as a pool of short-lived spheres, voxels changed only by overlapping spheres,
  igniting voxels spawning new spheres. Closest to the decompiled layout and a natural VFX anchor per sphere,
  but a grass fire needs hundreds of spheres (merging and caps become the work), conduction through a metal vein
  needs a second mechanism, and burn-out granularity follows sphere size. Its good parts are kept inside A
  (material/element tables, burning emits heat).
- C. GPU compute fields. Fast at scale, but every burn-out must be read back to the CPU to edit terrain, and
  readback stalls the frame in Godot. Chemistry only runs near the player, so the CPU is enough. Dropped.

## Design

### Fields and rules: one folder, a generated registry (the extensible part)

Each state and each rule lives in its own C++ file in `src/core/chemistry/rules/`. Adding a state means adding
files there. No shared file is edited, and no registry is maintained by hand (the user's requirement).

- A file declares what it adds with macros the generator can find: `DKV_CHEM_FIELD(name, ...)` for a field
  (resting value, relaxation rate, which material property sets its conductance), and `DKV_CHEM_RULE(name)` for
  a rule function (runs per active cell per tick, after conduction and relaxation). A state's field and its
  rules usually share one file.
- **The build generates the registry.** `SConscript` globs the folder, scans each file for those macros, and
  writes `build/gen/chem_registry.gen.cpp`: extern declarations plus the field and rule tables. It only rewrites
  the file when its content changes, so builds that don't touch the folder recompile nothing. The generator
  lives in `SConscript` and not `build.sh`, because games compile the addon by calling `SConscript` from their
  own SConstruct and never run `build.sh`. The rule files and the generated registry join `dk_sources`, and the
  host `selftest` target in `SConstruct` builds the same files.
- **Order**: rules run in file-name order, and files carry a numeric prefix (`10_conduction.cpp`,
  `20_wetness.cpp`, `30_fire.cpp`, `40_charge.cpp`, `50_phase.cpp`), so the order shows in the folder listing.
  Reordering means renaming a file. (My call.)
- `// ponytail: one rules folder in the addon; let SConscript take extra rule folders from a game when a game
  needs its own states.`

v1 fields:

| field | rest | conducts by | notes |
|---|---|---|---|
| `temperature` | the material's rest temperature (see below) | `thermal_conductivity`, `heat_capacity` | stored as deviation from rest |
| `wetness` | 0 | — (no spreading in v1) | 0..1; dries over time, faster when hot |
| `charge` | 0 | its own propagation rule (see *Rules*), by `electrical_resistivity`, lowered by wetness | decays fast; heats by resistivity (Joule) |
| `burn` | 0 | — | seconds of burning left; > 0 = burning |
| `fire_strength` | 0 | — | 0..1, the spread budget a burning cell carries (see *Rules*) |

All fields are stored as deviation from rest, so a cell at rest stores nothing and an untouched world costs
nothing. Rules are C++ and material properties are data.

### Material properties

Added to `VoxelMaterialDef` in a "Chemistry" inspector group (my call: one def per material id stays the single
place a material is described). Every property defaults to "inert", so existing material sets behave as today.

- `heat_capacity`, `thermal_conductivity`, `electrical_resistivity`
- `rest_temperature` — NaN/unset = the world's `ambient_temperature`. Lets ice sit below freezing in a warm
  world and stay put until something heats it (my call; see *Open for the user*).
- `ignition_temperature` (unset = never burns), `burn_duration` (s), `burn_temperature`
- `fire_spread` (0..1) — how much of its fire strength a cell passes on when it lights a neighbour. Wood ≈ 1 (a
  tree or hut burns down completely); grass a little below 1, so a grass fire burns a patch around where it was
  lit (about 10–15 m in the demo) and then dies.
- `burnt_material` — id it becomes when it burns out; -1 = removed (wood), or e.g. Soil for grass
- `melt_temperature` + `melted_material` (-1 = removed): "above T becomes X" (ice)
- `freeze_temperature` + `frozen_material`: "below T becomes X" (water → ice, when water exists)

### Rules (v1)

Run per active cell, per tick, after conduction and relaxation:

- **Ignition**: absolute temperature ≥ `ignition_temperature` and wetness below a threshold → `burn =
  burn_duration`. The cell's `fire_strength` is the strongest burning cell that heated it × its own
  `fire_spread`; a fire element lights with strength 1 (or its `fire_strength` value). Below a minimum strength
  the cell does not ignite, however hot it gets: this is what makes a grass fire stop on its own (the user's
  choice). Without it a fire would spread over the endless grass layer forever, following the player, since
  paused cells resume, and turning every chunk it reached into a saved edit.
- **Burning**: pulls its temperature toward `burn_temperature`; heat reaches solid cells within a small radius
  (1–2 cells, slightly biased upward), across air gaps, so fire climbs and jumps between leaves and bark. This is
  the "burning emits an element" rule. Wetness above a threshold puts it out. `burn` counts down; at 0 →
  `burnt_material`.
- **Drying**: wetness relaxes to 0, faster with heat; heating a wet cell spends heat on drying first (wet wood
  takes longer to catch).
- **Melt / freeze**: crossing the thresholds → the target material (or removal).
- **Charge propagation**: not neighbour diffusion, which moves about a cell per tick. Charge spreads as a
  wavefront through the connected region of conductive cells (low `electrical_resistivity`, or wet), advancing
  a fixed number of cells per tick (world `charge_speed`, e.g. 6–10 cells/tick), so a strike runs the length of
  a 10 m gold vein in a few tenths of a second: fast, but visibly travelling (the user's choice, for performance
  and the look). The amount reaching a cell falls with the resistance along its path; the front stops where it
  falls below a minimum, at the chemistry distance, or at the cell cap. A charge element keeps feeding its source
  cells while it lives; once it expires, charge decays.
- **Joule heating**: charge × resistivity adds heat, so lightning can light wood.

### Storage and the active set

- Per loaded chunk near a viewer that has non-rest cells: a chemistry chunk with one dense float array per field
  (16³ × 4 B per field) and a list or bitset of active cells. A chunk whose cells all return to rest is freed.
  `// ponytail: float per field per cell; quantize to u8/u16 if memory matters.`
- Only solid voxels (density ≥ 128, the iso surface) hold state. A dig that turns a cell to air drops its state;
  a build starts at rest.
- Chunk unload drops its chemistry: the fire goes out, the burned terrain stays burned.

### The tick

- Fixed rate, `chemistry_rate` on `VoxelWorld` (default 10 Hz), on a worker thread. The main thread never waits
  on it: it posts element operations into a queue and takes the previous tick's outputs (transitions, shader
  data, burning points, query snapshot).
- Only cells inside some viewer's `chemistry_distance` (new `VoxelViewer` property, default 20 m) are stepped.
  Outside, state pauses in place and resumes when a viewer returns.
- Order per tick: (1) elements write into overlapped cells, (2) conduction + relaxation per field, (3) rules,
  (4) collect transitions, (5) build outputs.
- A cap on stepped cells per tick keeps the cost bounded; past it, the cells farthest from a viewer wait.
  `// ponytail: farthest-first skip; time-slice across ticks if a huge fire needs every cell.`

### Transitions become edits

- The main thread applies each tick's transitions as one batched edit: per-voxel material swap or removal
  (density to air), through a new `Volume` method next to `edit()`. It marks chunks dirty, remeshes, rebuilds
  collision through the existing budgeted queue, and flags chunks `modified` so saves keep the result.
- Chemistry ignores `hardness`: whether a material burns or melts is its own property.
- `terrain_edited(aabb, result)` fires once per applied batch; `result` gains `"chemistry": true` so game code
  can tell a burn-out from a dig (debris should not burst from burning wood).
- The builder must keep remesh churn inside the frame budget. A forest fire removing cells every tick would
  remesh the same chunks 10 times a second, so transitions can be held and applied per chunk at a lower rate
  (e.g. 2–4 Hz). The p99 anti-goal decides it.

### Elements (the game's input)

```gdscript
var id := world.add_element_sphere(pos, 0.6, {temperature = 600.0}, 3.0)   # fire arrow, 3 s
world.add_element_box(xf, half, {wetness = 1.0}, 5.0)                      # rain over an area
world.add_element_sphere(hit, 1.5, {charge = 1.0}, 0.2)                    # lightning strike
world.move_element(id, new_xf)
world.remove_element(id)
```

- An element is a shape (sphere or box, reusing the edit shapes), a value per field, a rate, and a lifetime.
  Each tick it pulls every solid cell whose centre is inside it toward its values (`v += (target - v) * rate *
  dt`) and marks them active. A shape smaller than a cell writes into the cell holding its centre.
- An element over air does nothing. Elements' lifetimes count down even outside the chemistry distance.
- Values are keyed by field name, so a new field is usable from GDScript with no API change.

### Fragments

> Superseded: pieces are live voxel objects with per-cell chemistry and contact passes now — see
> `2026-11-28-live-fragments-design.md` (`docs/superpowers/specs/`). The one-state body below is gone.

- A `VoxelFragment` gets one state for the whole piece: temperature, wetness, charge, burn. Its chemical
  properties are those of its dominant material by volume (my call: a mostly-stone chunk with a little grass does
  not burn).
- `tear_sphere` gives the fragment the torn cells' state: mean temperature and wetness; burning if a significant
  share of the torn solid volume was burning, with the mean remaining burn time (builder picks the share).
- `world.track_fragment(fragment, node)` registers it with the body that carries it; each tick the world reads
  the node's transform (dropped when the node is freed or `untrack_fragment` is called).
- Each tick a tracked fragment exchanges with the terrain as a sphere at its centre, radius from its mesh bounds:
  - **out**: while hot or burning it acts as a heat element, so grass where it lands catches fire;
  - **in**: its temperature/wetness/charge are pulled toward the cells it overlaps, so dropping it into a fire
    lights it and into wet ground dampens it.
- When `burn` reaches 0, the fragment burns out: `fragment_burned_out(fragment)` fires and the game frees the
  body. No shrinking. `merge_fragment` writes the fragment's state into the cells it builds, so a burning chunk
  fused into a wall keeps burning there.
- Fragment rendering shows its state through instance uniforms on the fragment material (whole-object state).

### Showing it

- The world keeps a 3D texture centred on the nearest viewer covering the chemistry distance (e.g. 64³–96³
  cells, RGBA8: temperature, wetness, burn, charge), updated from each tick's output (dirty regions only), and
  pushes it with its origin and size to the terrain material, as it does the material arrays. Cells outside it
  read as rest. `// ponytail: one texture around the nearest viewer; one per viewer if split-screen arrives.`
- `voxel_terrain.gdshaderinc` samples it: wet darkens albedo and lowers roughness, heat tints and glows, burning
  emits, charge flickers. The cel shader variant includes the same.
- `world.get_burning_points(aabb) -> PackedVector3Array`: a sparse sample of burning cells for the game's flame
  and smoke VFX.
- `world.get_chemistry(pos) -> Dictionary`: field values (absolute temperature) at a point, for gameplay
  (damage near fire, a charged-metal puzzle).

### Demo

- New materials: Wood (burns out, removed), Ice (rest below freezing, melts, removed), Scorched soil (what grass
  burns to), plus chemistry properties on Bark, Leaves (burn out), Grass (burns to scorched soil), Gold/metal ore
  (conducts charge and heat).
- Tools: fire (throws a fire element), frost (cold element), splash (wetness), lightning (charge); ice in the
  build palette. Flames from `get_burning_points` on a particle emitter. `voxel_grab.gd` tracks its fragments and
  frees one on `fragment_burned_out`.
- The demo trees burn down; the procedural profile gets a small wooden hut by the ruins.

## Testing

- `selftest` (core, no Godot): heat conducts and relaxes back to rest, and a settled chunk frees its storage; an
  element raises cells it overlaps and nothing outside; wood ignites at its threshold and burns out into removal
  after `burn_duration`; wet wood ignites later than dry wood; grass becomes its `burnt_material`; ice at its
  rest temperature stays, and melts when heated; a grass fire lit on an endless grass plane stops within its
  budget while a wooden column lit at the base burns to the top; charge runs the length of a gold vein within the
  expected number of ticks and does not enter stone;
  cells outside the chemistry distance do not change.
- `run_tests.gd` (Godot): a fire element on a wooden box burns it away, `terrain_edited` fires with
  `chemistry: true`, and the chunk's collision follows; a fragment torn from burning wood burns out and emits
  `fragment_burned_out`; a burning fragment dropped on grass ignites it; walking away pauses a fire and coming
  back resumes it; burned terrain survives unload/reload.
- Benchmark: a `bench_render.gd` phase that lights the grove (trees plus the grass around them) next to the player
  and walks through it while it burns out holds 1080p 60 fps p99 on the M1.

## Decided with the user

- Grass fires stop on their own through the `fire_spread` budget; wood burns completely.
- Charge runs along connected conductors as a fast, travelling front, not instantly and not by slow diffusion.
- Ice in a warm world stays until something heats it (`rest_temperature`). No slow ambient melt in v1.
- Rules and states are separate files in one folder, and the build generates their registry.

## Left to the builder

- File split outside the rules folder (likely `core/chemistry/chemistry.{h,cpp}` Godot-free, Godot side in
  `core/voxel_chemistry.cpp`), the exact macro arguments and the generator's parsing, the worker
  handoff, and how the query snapshot is shared without the main thread waiting.
- Numeric defaults: rates, thresholds, radiant reach, burning-share for torn fragments, texture size, the cell
  cap, transition apply rate.
- Fire spread variation (randomness) so it does not read as a cellular front.
- Element shape set beyond sphere and box.
