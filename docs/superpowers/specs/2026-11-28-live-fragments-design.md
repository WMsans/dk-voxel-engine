# Live voxel fragments — design

Source: `flooded_city_tower_gdd.md`, section 3 option 3 (selected there), plus the engine needs in sections 4–6.
Items marked **(my call)** were filled in by the author and are open to correction.

## Intent

In the game, players weld torn terrain into towers and vehicles. Voxels are meant to be destroyed everywhere, so a
`VoxelFragment` must stay a live voxel object after it leaves the terrain: carved, burned, frozen and electrified
cell by cell, also while welded inside a moving `BondServer` assembly. The creator benchmarks this before the game
goes into production, so the benchmark is part of the work.

## How it works today

- `VoxelFragment` keeps the captured `SdfGrid` but nothing edits it. Its mesh is built once.
- A tracked fragment is one `chem::Sim::Body`: a sphere with one state, whose properties are its dominant
  material's. It exchanges with terrain only, and vanishes whole when its burn ends.
- Collision is the caller's single convex hull (`demo/voxel_grab.gd`), which plugs any hole.
- `BondServer::absorb` copies a part's shapes when welding and never looks again.
- Outside the one snapshot cube (around the viewer nearest the world origin), `get_chemistry` returns rest, and
  `get_burning_points` and the state `tear_sphere` hands over see nothing.

## Goals

1. Carve a fragment anywhere, at any transform, welded or not, with a visible and physical hole.
2. Full per-cell chemistry inside every tracked fragment, with the existing rule files.
3. Heat, fire and charge pass between touching fragments, and between fragments and terrain.
4. A piece cut through becomes separate fragments.
5. Chemistry queries work around every viewer, so a host can serve four players.
6. Fire dies and cells soak below the game's flat flood plane.
7. A benchmark that shows what this costs.

## Non-goals

- Networking (decided with the user). All fragment changes go through one cell-change list per fragment, so a
  later sync has a single place to listen. No serialization now.
- City generator, mutants, Tower Core, devices, durability, submerged-part culling: game code.
- Anchoring an assembly to the world: `BondServer` has no anchor today. A `tk_build` project, needed before the game.
- Volumetric flood. The flood is a height; voxel water stays a tool.
- Structural stress. Only connectivity counts.

## Anti-goals

- Slower terrain chemistry when no fragment exists.
- A fragment at rest costing anything per tick beyond a bounds check.
- The main thread waiting on a chemistry tick or on a fragment mesh.
- Changes to the voxel format, saves or mesher seams. `selftest` and `tests/run_tests.gd` keep passing, apart from
  the tests that assert the old one-state body, which are rewritten.

## Constraints

Godot 4.7, godot-cpp, C++17, Jolt. Core stays Godot-free and covered by `selftest`. Rules live in
`core/chemistry/rules/` with a generated registry; a new state still needs no shared-file edit. Jolt cannot
simulate moving triangle meshes. 32 material slots.

## Approaches

**Where chemistry runs.** The user picked A.

- **A. One `Sim` per fragment (chosen).** Each fragment is a small bounded `Volume` with its own `Sim`; a contact
  pass exchanges between touching cells in world space. Reuses edit, mesh, transition and rule code as they are.
  Charge crosses joints only in contact passes, so several run per tick.
- B. One `Sim` over all grids. Full-speed joints, but every neighbour lookup pays for it, terrain included.
- C. Stamp fragments into a shared world grid each tick. No joints, but rotation blurs and loses state.

**Collision after carving.** The user picked merged boxes.

- **Merged boxes (chosen).** Holes exact to one cell; 8 boxes for an 8×4×1 m wall with a hole, 155 for a 4 m ball,
  about 30 µs to compute. Round pieces get stepped collision under a smooth mesh.
- Block hulls (1 m: 358 for the ball, 2 m: 77). Plug holes smaller than a block.

## Design

### Fragment core

- `FragmentCore` (Godot-free, held by `shared_ptr`): a bounded `Volume` at the world's cell size with the world's
  hardness and inner tables. It replaces `VoxelFragment::grid`. The main thread, mesh workers and chemistry thread
  share it through the Volume's own lock, so a freed fragment never dangles.
- The captured grid is trimmed to its solid bounds before the Volume is made, so pieces up to about 2 m radius fit
  one 16³ chunk (chemistry storage is 99 KB per active chunk).
- The local frame never moves. The mesh origin stays the centre of mass at tear time, so carving does not shift the
  node. `get_center_of_mass()` returns the current one in local space, for the game's body settings.
- Fragment volumes hold no water: a transition to the water id (melting ice) removes the cell.
- `merge_fragment` reads the live Volume, and writes the live per-cell state rather than one mean.
- `tear_sphere` keeps each torn cell's chemical state instead of a mean. The old limit (a whole `burn_duration` for
  a torn burning piece) goes away.
- `tear_box(transform, half_extents, power)` is new: the GDD's cutting tools, and flat slabs are where boxes are
  cheapest. Half extents up to 8 m. **(my call)**

### Carving

```gdscript
var r := fragment.dig_sphere(global_pos, radius, power)   # same result dictionary as world.dig_sphere
fragment.dig_box(global_xf, half, power, sharp)
for f in world.get_fragments_in(aabb): f.dig_sphere(pos, 2.0, 2)   # a bomb: terrain + fragments
```

- Coordinates are global, through the tracked node's transform. An untracked fragment reports an error.
- Hardness and inner materials behave as on terrain. No fragment build or smooth yet: welding is how players add.
- Signals on `VoxelWorld`: `fragment_changed(fragment, result)` once per edit or per applied chemistry batch
  (`"chemistry": true`), emitted once its new mesh and boxes are both ready.

### Splitting

- After every removal, solid cells are grouped by face connectivity. The largest group stays in the fragment. Every
  other group of at least 8 cells becomes a new `VoxelFragment` in the same local frame, with its cells' chemistry.
  Smaller groups are deleted and counted in `removed`, so debris can show them.
- `fragment_split(fragment, pieces)` hands the pieces over; the game puts them on bodies at the old transform.
- `world.fragments_touch(a, b)` uses the contact test below. The game re-bonds each former neighbour to whichever
  piece it touches, and drops bonds whose contact was carved away. That is how a severed section falls.
- A fragment with no solid cell left emits `fragment_burned_out` when chemistry emptied it, or returns
  `"empty": true` from the dig. This replaces vanishing whole: pieces now burn away cell by cell.

### Mesh and collision

- Remeshing runs on the existing workers, whole fragment per job, latest version wins. **(my call:** per-chunk
  remesh only if the benchmark asks; 0.8 ms at 2 m radius, 14 ms at 8 m, off the main thread.**)**
- The main thread uploads finished meshes nearest-first within a frame budget, at least one a frame.
- An uncarved fragment keeps the convex hull from its mesh. From the first change on, collision is greedy merged
  boxes over solid samples, computed in the same worker job.
- `fragment.update_body(body)` rewrites a `CollisionObject3D`'s shapes from the fragment. It takes the body out of
  its physics space for the rewrite. Measured per swap of 8 boxes: 0.3 ms against 2.3 ms live in a 100-part,
  800-shape body; 1.6 against 20 ms at 1000 parts. Velocity survives.
- A burning fragment updates mesh and collision at most twice a second, as burning chunks do.

### Chemistry

- `ChemState` keeps one `Sim` per tracked fragment, its transform and bounds. The main thread publishes transforms
  as one latest-value array, only for nodes that moved, not as queued ops.
- Each tick, a fragment outside every zone is skipped. Zones, elements and the flood plane are converted into its
  local space. A fragment with no active cell, no overlapping element and no active contact does no work.
- The world's cell cap covers terrain and fragments together.
- `Sim::Body` and everything built on it (`step_bodies`, `BodyOut`, `add_body`, `track_fragment`'s sphere) is
  deleted. `track_fragment(fragment, node)` keeps its name and meaning.
- `get_temperature`, `get_wetness` and `get_charge` become means over solid cells; `is_burning` is true while any
  cell burns. New: `fragment.get_chemistry(global_pos)`. `get_burning_points` includes fragment cells.

### Contact pass

- Runs after the per-`Sim` rules. Broadphase over fragment bounds, then each active surface cell is mapped into the
  other grid (fragment or terrain).
- What crosses is declared in the rule files with a third macro, `DKV_CHEM_CONTACT(name)`, taking the two cells and
  `dt`, and collected by the same generator. v1: temperature conduction, fire's radiant heat and strength offer,
  charge's offer, soaking from terrain water. Same formulas and gates as inside one grid.
- Touching, as behaviour: flush faces at any relative rotation or grid offset always couple; surfaces one cell
  (0.5 m) apart never conduct heat or charge. Radiant fire keeps its own reach.
- A charge front crosses at least 4 joints per tick, so it runs a 10-part mast in about 0.3 s at 10 Hz.
- Results must not depend on fragment iteration order: read one set of values, then apply.

### Showing it

Per-vertex state in `CUSTOM0` (the existing RGBA8 encoding, from the nearest solid cell), refreshed at 2 Hz for
fragments with active cells. The `VOXEL_FRAGMENT` shader variant reads it. `chem_instance` and `get_chem_color()`
are removed, so a game no longer pushes instance parameters. **(my call)**

### Co-op queries and flood

- The snapshot carries active chunks sparsely, for all zones. `get_chemistry`, `get_burning_points` and
  `tear_sphere` read that. The cube stays for the shader only, around the viewer nearest the active camera (the
  first viewer when there is none, as on a headless host).
- `VoxelWorld.flood_height` (global y, NaN = none, the default). A cell below it counts as touching water: soaked,
  not ignitable, and put out when burning. It activates nothing by itself, so submerged floors cost nothing.

### tk_build

`BondServer.refresh_parts(parts)`: re-copies each part's shapes into its assembly, one off-space pass per assembly,
then recomputes mass and centre of mass and drops the cached AABB. Velocities, `part_from_hit` and hub joints must
survive. Nothing else in `tk_build` changes. Done on its own branch in that repo.

### Demo

Digging and bombs carve loose chunks, pieces of a split become loose chunks, and burning chunks burn away cell by
cell. `voxel_grab.gd` handles `fragment_changed`, `fragment_split` and `fragment_burned_out`.

## Testing

- `selftest`: carving removes only cells inside the shape and respects hardness; a bar cut in two splits into two,
  with state kept; slivers are counted as removed; boxes cover exactly the solid samples without overlap; fire
  climbs a stack of fragments and lights terrain; charge runs a chain of 10 fragments in the stated time and stops
  at a one-cell gap; contact is symmetric and order-independent at odd rotations; fragments outside zones pause;
  melting ice vanishes; fire stops at `flood_height`; a world without fragments gives the same results as before.
- `run_tests.gd`: a body falls through a hole carved in a fragment; a carved slab at rest stays at rest; a split
  emits its pieces; freeing a node mid-job is quiet; merge after carving keeps the hole; two viewers far apart both
  get correct `get_chemistry`; `flood_height` works on a moved world.
- tk_build: `refresh_parts` on a moving 100-part build keeps its velocity, hits, mass and hub joints.

## Benchmark and targets (my call)

`bench_core.gd` and `bench_render.gd` gain a fragments phase: one compound body of 2 m pieces (no tk dependency).

| Case | Target |
|---|---|
| 300 tracked, all at rest | ≤ 0.2 ms main thread a frame, ≤ 1 ms tick |
| 300 tracked, 30 burning, body moving | ≤ 2 ms added main-thread p99, tick ≤ 50 ms |
| 10 carves a second into it | ≤ 2 ms added main-thread p99, hole in mesh and collision ≤ 100 ms |
| Rain over all 300 | tick and memory reported; tick ≤ 100 ms |

Missed targets are reported as missed, with the cost's source.

## Left to the builder

File split, worker and snapshot handoff details, the contact probe, broadphase structure, frame budgets, and how
the charge passes are interleaved with the rule sweeps.
