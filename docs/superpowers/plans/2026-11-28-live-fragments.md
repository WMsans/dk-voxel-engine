# Live Voxel Fragments Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Every torn `VoxelFragment` stays a live voxel object: carved, split, burned, frozen and charged per cell, at any transform, also while welded.

**Architecture:** A Godot-free `FragmentCore` (small bounded `Volume`) replaces the fragment's `SdfGrid`. `chem::SimSet` steps the terrain `Sim` plus one `Sim` per tracked fragment, then a contact pass exchanges between touching cells. Meshing and collision boxes run on the existing workers; transitions apply on the main thread as they do for terrain.

**Tech Stack:** Godot 4.7, godot-cpp, C++17, Jolt, SCons, Python registry generator.

**Spec:** `docs/superpowers/specs/2026-11-28-live-fragments-design.md`

## Global Constraints

- Core (`FragmentCore`, `Sim`, `SimSet`, rules) includes no Godot header and is built by `scons selftest`.
- Voxel format, saves and mesher seams do not change; `DEMO_WORLD_HASH` in `selftest.cpp` stays the same.
- Terrain chemistry with no fragments gives the same results as before.
- The main thread never waits on a chemistry tick or a fragment mesh.
- A new state needs no shared-file edit: fields, rules and contacts are collected from `core/chemistry/rules/`.
- No networking and no serialization.
- Units: 0.5 m default cell; sliver = fewer than 8 cells; chemistry mesh updates at most every 0.5 s; transitions gathered every 0.25 s, at most 128 applied a frame.
- Every task ends with both suites green: `./build.sh --test` (from `addons/dk_voxel`) and `godot --headless --path . -s tests/run_tests.gd`, unless it says otherwise.
- Work on branch `live-fragments`, not `main`.

## Review Focus

1. A node freed, or `reset()` called (also from inside a signal handler), while a mesh job or tick is in flight: no error, no crash, no signal for it. → Tasks 2, 5
2. Two digs on one fragment in the same frame, both splitting it: every piece is emitted exactly once and total volume is conserved. → Task 2
3. A dig that misses, or removes everything: no signal on a miss; `"empty": true` once when nothing is left. → Task 2
4. A scaled body node, and a moved and rotated `VoxelWorld`: digs, chemistry and flood land where the mesh is drawn. → Tasks 2, 5
5. `untrack_fragment` then `track_fragment` on another node: the fire resumes where it was, instead of restarting or vanishing. → Task 5

## File Structure

| File | Responsibility |
|---|---|
| `src/core/fragment_core.{h,cpp}` (new) | Volume in a fragment's local frame: trim, carve, split, boxes, touch probe |
| `src/core/voxel_fragment.{h,cpp}` (new) | `VoxelFragment` class (moved out of `voxel_world.*`) and the world's fragment methods |
| `src/core/chemistry/sim_set.{h,cpp}` (new) | Terrain sim + fragment sims, contact pass |
| `src/core/chemistry/sim.{h,cpp}`, `chem.h`, `rules/*` | Phased tick, seeds, outside water, contact definitions |
| `src/core/voxel_chemistry.{h,cpp}` | Thread and sparse snapshot over `SimSet` |
| `src/core/voxel_world.*`, `voxel_world_state.h`, `voxel_stream.cpp` | Jobs, properties, queries |
| `tools/gen_chem_registry.py`, `SConscript`, `SConstruct` | Contacts in the registry, new sources |

Paths below are relative to `addons/dk_voxel/` unless they start with `demo/`, `tests/` or `benchmarks/`.

---

### Task 1: FragmentCore

**Files:** Create `src/core/fragment_core.{h,cpp}`. Modify `SConscript`, `SConstruct` (both source lists). Test: `src/selftest.cpp`.

**Interfaces — Produces** (namespace `dkv`):

```cpp
struct Pose { Vec3 t; float b[9]; Vec3 to(Vec3 local) const; Vec3 from(Vec3 p) const; }; // rigid, row-major like Volume::edit
struct LocalBox { Vec3 min, max; };            // metres, local frame
class FragmentCore {
public:
	Volume vol;                                // bounded, water_id = -1
	Vec3 origin;                               // local position of sample (0,0,0); local 0 = mesh origin
	struct Bounds { int lo[3], hi[3]; };       // inclusive solid sample bounds; lo > hi when empty
	Bounds bounds() const;                     // mutex-guarded copy: dig/split write it on the main thread, SimSet reads it on its own
	static std::shared_ptr<FragmentCore> make(const SdfGrid &g, Vec3 pivot, const Volume &rules);
	void copy_rules(const Volume &v);          // hardness, inner, expose_inner
	Vec3 sample_pos(int x, int y, int z) const;
	EditResult dig(Shape s, Vec3 local_center, Vec3 half, const float basis[9], int power, bool sharp);
	struct Split { std::vector<std::shared_ptr<FragmentCore>> pieces; std::vector<std::array<int,3>> offsets; std::array<float,256> slivers{}; };
	Split split();                             // piece sample + offset = this fragment's sample
	float solid(Vec3 &center, float *per_material) const; // m^3, local centre of mass
	int solid_cells() const;                   // samples with d >= 128
	SdfGrid grid() const;                      // local frame, for merge
	MeshData mesh() const;                     // local frame, LOD 0
	std::vector<LocalBox> boxes() const;
	bool contact(const Pose &self, int x, int y, int z, const Volume &other, const Pose &op, int out[3]) const;
	static bool touch(const FragmentCore &a, const Pose &pa, const FragmentCore &b, const Pose &pb);
};
// Shared by contact() and SimSet's terrain side. `pose` maps vol metres to common space.
bool probe_contact(const Volume &a, const Pose &pa, int x, int y, int z, const Volume &b, const Pose &pb, int out[3]);
```

- [ ] **Step 1: Write failing selftest groups** (block comment per group, `CHECK` macros):
  - *trim*: `make` of `lumpy_ball` radius 2 m, 0.5 m cells → `vol.chunk_count() == 1`; `solid()` equals `grid_solid` of the source within 1 %; mesh closed (every directed edge matched) and its volume within 1 % of `mesh_grid`'s.
  - *frame*: mesh origin stays put after `dig`: all mesh vertices more than 1 cell from the cut are unchanged.
  - *carve*: dig a 1 m sphere in an 8×4×1 m slab: no solid sample inside radius − 1 cell, every sample beyond radius + 1 cell unchanged; a material with `hardness` 5 survives `power` 4; `inner` material appears at the cut.
  - *boxes*: whole slab → 1 box; slab with hole, ball, and an empty core (0 boxes): each solid sample's unit cell (sample ± half a cell) is covered exactly once, no air sample covered.
  - *split*: a 10×1×1 m bar cut in the middle → 1 piece; `solid_cells` before = after + piece + cut; piece geometry at `offset` matches the original samples; the larger half stays; a 3-cell remnant is in `slivers`, not a piece; an uncut core → no pieces.
  - *touch*: two slabs flush → true at relative rotations 0°, 30°, 45° about the contact normal and grid offsets 0, 0.1, 0.25 m; gap of one cell → false; one-cell-thick slabs flush → true.
- [ ] **Step 2:** Run `scons selftest`. Expected: compile failure, `fragment_core.h` not found.
- [ ] **Step 3: Implement.**
  - `make`: crop `g` to solid samples plus a 2-sample margin, offset by the 1-voxel air border `mesh_grid` uses. Build through `Volume::edit(MESH, BUILD)` as `mesh_grid` does.
  - `split`: 6-connected flood over samples with `d >= 128`. A piece takes its solid samples and the densities of air samples 26-adjacent to them. The parent zeroes those solid samples, and any air sample no longer 26-adjacent to its own solids. Pieces are trimmed like `make`.
  - `boxes`: greedy x, then y, then z growth over solid samples.
  - `probe_contact`: for each of the 6 axes whose neighbour sample is air, find the surface distance along that axis by linear interpolation to 127.5, step 0.25 cell further, map to the other volume, and accept when its trilinear density is ≥ 127.5. `out` is the most solid of the 8 surrounding samples. (Per axis, not along the gradient: a one-cell wall's gradient is zero.)
- [ ] **Step 4:** `./build.sh --test` → `ALL CORE TESTS PASSED`.
- [ ] **Step 5:** Commit `feat(fragment): FragmentCore carves, splits and boxes a local voxel grid`.

---

### Task 2: Carving, splitting and collision in Godot

Chemistry keeps using the old `Sim::Body` in this task; Task 5 replaces it.

**Files:** Create `src/core/voxel_fragment.{h,cpp}`. Modify `src/core/voxel_world.{h,cpp}`, `voxel_world_state.h`, `voxel_stream.cpp` (worker), `voxel_materials.cpp` (`apply_material_rules` → `copy_rules` on tracked cores), `register_types.cpp`, `SConscript`. Test: `tests/run_tests.gd` (new `fragment_checks()`, called from `_initialize`).

**Interfaces — Consumes:** Task 1. **Produces** (GDScript-visible unless noted):

```
VoxelFragment.dig_sphere(global_center: Vector3, radius: float, power: int = 0) -> Dictionary
VoxelFragment.dig_box(global_xf: Transform3D, half: Vector3, power: int = 0, sharp: bool = false) -> Dictionary
VoxelFragment.get_center_of_mass() -> Vector3            # local, current
VoxelFragment.get_collision_boxes() -> Array[AABB]       # local; empty = uncarved, use the hull
VoxelFragment.update_body(body: CollisionObject3D) -> void
VoxelFragment.get_density(global_pos: Vector3) -> float  # 0..1
VoxelWorld.tear_box(xf, half, power = 0) -> VoxelFragment
VoxelWorld.get_fragments_in(aabb) -> Array[VoxelFragment]
VoxelWorld.fragments_touch(a, b) -> bool
signal fragment_changed(fragment, result)
signal fragment_split(fragment, pieces: Array[VoxelFragment])
C++: VoxelFragment::core (shared_ptr<FragmentCore>), ::pose() -> dkv::Pose (local -> world-volume space, orthonormalized)
C++: dkv::WorldState::Job gains `cores` (parent + pieces), `fragment_id`, `fragment_version`
```

Dig dictionary: `changed`, `removed`, `volume` (shaped as `world.dig_sphere`), plus `empty`. Existing getters, `tear_sphere` and `merge_fragment` keep their signatures. `get_volume`/`get_materials` report the current state.

- [ ] **Step 1: Write failing tests** in `fragment_checks()`:
  - a ball dropped through a 1 m-radius hole dug in a held 8×4×1 m `tear_box` slab falls through; the same drop on an uncarved slab rests on it.
  - the dig's hole follows a body turned 40° about Y and moved, and a body scaled by 2 is treated as unscaled (Review Focus 4); same on a `VoxelWorld` moved and rotated.
  - `fragment_changed` fires once per dig, after `get_mesh()` and `get_collision_boxes()` both show the hole; a dig that misses fires nothing and returns `changed == false` (Focus 3).
  - cutting a slab fires `fragment_split` with 1 piece; `fragment.volume + piece.volume + removed` equals the start within 2 %.
  - two cutting digs in one frame on one slab: 2 pieces in total, none repeated, volume conserved within 2 % (Focus 2).
  - digging everything returns `empty == true` once; the next dig returns `changed == false` (Focus 3).
  - freeing the node the frame after a dig, and calling `world.reset()` inside a `fragment_changed` handler: no errors in 60 frames (Focus 1).
  - a carved slab lying on the ground moves less than 0.05 m in 2 s.
  - `update_body` on a moving body keeps `linear_velocity` within 1 %; calling it twice leaves the same shape count.
  - `fragments_touch`: true for two slabs placed flush, false after digging the touching part away.
  - merging after carving keeps the hole (`get_density` at its centre < 0.5).
  - `dig_sphere` on an untracked fragment returns `changed == false` and reports an error.
  - `tear_box` with a half extent of 8.5 is rejected with an error and returns null.
- [ ] **Step 2:** Run the Godot suite. Expected: failures on the missing methods.
- [ ] **Step 3: Implement.**
  - Dig: convert through `pose()`, `core->dig`, then `core->split()` on the main thread; bump the version; queue one urgent job with the parent and its new pieces. The worker runs `mesh()` and `boxes()` for each. On result, drop it when the fragment or generation is gone. The parent takes the result only if its version is current. Pieces are always emitted, once. Emit `fragment_changed`, then `fragment_split`, iterating copies because handlers may reset the world.
  - Uploads: at most 2 ms a frame, nearest viewer first, at least one.
  - `update_body`: remember `body_get_space`, set none, remove shape owners that are not `CollisionShape3D` nodes, add the hull or one owner per box (owner = body), restore the space.
  - Uncarved: hull from the mesh. First successful dig switches to boxes for good.
- [ ] **Step 4:** Both suites pass.
- [ ] **Step 5:** Commit `feat(fragment): dig, split and box collision on live fragments; tear_box`.

---

### Task 3: Sim phases, seeds and outside water

**Files:** Modify `src/core/chemistry/sim.{h,cpp}`. Test: `src/selftest.cpp`.

**Interfaces — Produces** (namespace `dkv::chem`):

```cpp
struct SeedCell { int x, y, z; float v[FIELD_COUNT]; };                // deviations
// Sim:
void begin(const Volume &vol, const std::vector<Zone> &zones, const std::vector<Element> &extra, float dt); // copy, drop, cap, seeds, elements
void rules(float dt);
void end(std::vector<CellChange> &out);                                 // settle, hand over transitions
void tick(...);                                                         // unchanged signature: begin + rules + end
void seed(std::vector<SeedCell> cells);                                 // applied in the next begin()
const std::unordered_map<int, Element> &all_elements() const;
std::function<bool(Vec3)> outside_water;                                // local metres; null = none. touches_water() also asks it
template <class F> void each_stored(F &&f) const;                       // (x, y, z, const float *v) for every active cell
```

- [ ] **Step 1: Failing selftest groups:** `begin+rules+end` equals `tick` on the existing wood-column fire, field for field over 50 ticks; a seed with `burn = 2` burns that cell out within 2.2 s; a seed on air is ignored; an `extra` element heats cells and needs no id; `outside_water = y < 4` leaves every column cell below 4 m unburnt while cells above burn, and a resting cell below 4 m stays inactive.
- [ ] **Step 2:** `scons selftest` → compile failure.
- [ ] **Step 3:** Implement. `copy_voxels` also roots seed and `extra` chunks. `Body` stays until Task 5.
- [ ] **Step 4:** `./build.sh --test` passes, with every earlier group unchanged.
- [ ] **Step 5:** Commit `refactor(chem): phased Sim tick, seeds and an outside-water hook`.

---

### Task 4: SimSet and the contact pass

**Files:** Create `src/core/chemistry/sim_set.{h,cpp}`. Modify `chem.h`, `rules/10_temperature.cpp`, `rules/30_fire.cpp`, `rules/40_charge.cpp`, `tools/gen_chem_registry.py`, `SConscript`, `SConstruct`. Test: `src/selftest.cpp`.

**Interfaces — Consumes:** Tasks 1, 3. **Produces:**

```cpp
struct ContactCell { const MaterialProps &p; const float *v; float rest[FIELD_COUNT]; }; // v = deviations, null = at rest
struct ContactOut {                     // into the target cell; combined over all contacts, then applied
	void pull(FieldId f, float target_deviation, float fraction); // sum of fractions above 1 is scaled back to 1
	void raise(FieldId f, float deviation);                       // max
};
struct ContactDef {
	const char *name; int passes;
	void (*pair)(const ContactCell &from, const ContactCell &to, ContactOut &out, float dt);
	void (*after)(Sim &, float dt);     // run after each pass on sims that received something; may be null
};
extern const ContactDef *const CONTACTS[]; extern const int CONTACT_COUNT;   // generated
#define DKV_CHEM_CONTACT(id, ...)        // same shape as DKV_CHEM_FIELD

class SimSet {
public:
	explicit SimSet(float cell);
	Sim &terrain();
	void put(int id, std::shared_ptr<FragmentCore> core, const Pose &pose, std::vector<SeedCell> seed);
	void move(int id, const Pose &pose);
	void remove(int id);
	const Sim *fragment(int id) const;
	void set_rules(const MaterialProps table[256], const World &w, int water_id);  // terrain and all fragments
	void set_flood(Vec3 up, float height);          // terrain-volume space: water where up.dot(p) < height
	void clear_flood();
	void tick(const Volume &vol, const std::vector<Zone> &zones, float dt, std::vector<CellChange> &out,
			std::unordered_map<int, std::vector<CellChange>> &fragment_out);
	int stepped_fragments() const;                  // in the last tick, for tests and stats
};
```

- [ ] **Step 1: Failing selftest groups:**
  - *no fragments*: `SimSet` equals `Sim` on the pond-fire setup, field for field over 100 ticks.
  - *fire*: 5 wood cubes (2 m) stacked flush at rotations 0/20/40/60/80° burn to the top from one lit at the base; a burning fragment lying on grass lights terrain; burning terrain lights a fragment.
  - *charge*: 10 metal bars (2 m) end to end: far end charged within 4 ticks at 10 Hz with `charge_speed` 8, and not within 1; a one-cell gap in the chain stops it; a non-conductive fragment in the chain stops it.
  - *symmetry*: two equal cubes, one hot: total heat before and after one conduction pass agrees within 1e-3; inserting fragments in reverse id order gives identical fields.
  - *pause*: a burning fragment outside every zone is unchanged after 20 ticks and continues when a zone returns; `stepped_fragments() == 0` for 300 fragments at rest in the zone.
  - *elements*: a sphere element heats the cells it covers of a turned fragment and no others (true positions: sample ± 0.01 m).
  - *water*: a fragment melting into the water id removes the cell (`to == REMOVE`); a burning fragment half in terrain water, and half below `set_flood`, keeps burning only above.
  - *cap*: `cell_cap = 100` with two wet fragments steps at most 100 cells in total, nearest zone first.
- [ ] **Step 2:** `scons selftest` → compile failure.
- [ ] **Step 3: Implement.**
  - Generator: collect `DKV_CHEM_CONTACT` like fields; duplicate ids are an error.
  - Fragment sims have `water_id = -1`; zones, elements and flood go to local space shifted half a cell, so a sim's cell centre is the sample's true position. `outside_water` = flood test or `vol.in_liquid` at that point.
  - Skip a fragment with no active cells, seeds, overlapping element or contact write. Terrain gets the cap first, then fragments by distance to the nearest zone, with what is left (minimum 1, since 0 means unlimited).
  - Contact pass: broadphase over world bounds; pairs found from the active surface cells of either side with `probe_contact`, deduplicated; `pair` called once in each direction; writes collected, then applied. A resting target activates only when the change exceeds the field's epsilon and it is in a zone.
  - Temperature: `pull(from deviation, min(k·dt, cap/6)/cap)`, passes 1. Fire: pull to `burn_temperature` and raise the offer with the `RADIANT_RATE` terms, passes 1. Charge: the existing offer formula, passes 4, `after` = the existing sweep loop, factored into a function the rule also calls.
- [ ] **Step 4:** `./build.sh --test` passes.
- [ ] **Step 5:** Commit `feat(chem): a Sim per fragment and a contact pass between touching cells`.

---

### Task 5: Live fragment chemistry in the world

**Files:** Modify `src/core/voxel_chemistry.{h,cpp}`, `voxel_fragment.{h,cpp}`, `voxel_world.{h,cpp}`, `sim.{h,cpp}` (delete `Body`), `src/selftest.cpp` (delete or port the `add_body` groups). Test: `tests/run_tests.gd`.

**Interfaces — Consumes:** Tasks 2–4. **Produces:**

```
VoxelFragment.get_chemistry(global_pos) -> Dictionary    # keys as VoxelWorld.get_chemistry
VoxelWorld.flood_height: float                           # global y; NAN = none (default)
get_stats() gains: fragments, fragments_stepped, chem_tick_ms, chem_bytes
signal fragment_burned_out(fragment)                     # now: chemistry removed its last cell
C++ Snapshot: sparse active cells (deviations) per terrain chunk and per fragment id; cube for the shader only
```

- [ ] **Step 1: Failing tests** (port the existing fragment chemistry checks at `run_tests.gd:1608-1692` and `demo_checks` to cell-by-cell burning):
  - a wooden fragment lit at one end loses volume over time before it is gone; `fragment_changed` results carry `chemistry: true`; `fragment_burned_out` fires once, at the end.
  - burning one fragment through the middle fires `fragment_split`, and the piece is still burning once tracked.
  - a torn burning piece keeps the remaining burn: torn 1 s before burn-out, it is out within 1.5 s.
  - `untrack` then `track` on another node keeps it burning (Focus 5).
  - two viewers 200 m apart: `get_chemistry`, `get_burning_points` and a torn fragment's state are right at both fires.
  - `flood_height` raised over a burning wall puts it out; set on a world moved by (0, 30, 0) it acts at the global height (Focus 4); NAN disables it.
  - freeing a tracked burning node, and `reset()` inside `fragment_burned_out`: no errors, no late signals (Focus 1).
  - merging a half-burning fragment leaves the burning half burning and the other half at rest.
- [ ] **Step 2:** Run the Godot suite. Expected: the new checks fail.
- [ ] **Step 3: Implement.**
  - `ChemState` owns a `SimSet`. Transforms: one mutex-guarded latest-value map, written only when the pose changed. Ops for put/remove. Seeds for `track`, split pieces, tear and merge come from `Snapshot` cells on the main thread.
  - Fragment transitions join the 0.25 s gather and the 128-a-frame drain, through `core->vol.apply_cells`, then the Task 2 split and remesh path, at most one job per fragment per 0.5 s. `terrain_edited` is for terrain only.
  - The cube follows the viewer nearest the active camera, else the first viewer.
  - Delete `Sim::Body`, `step_bodies`, `BodyOut`, `add_body`/`move_body`/`remove_body`, `take_burned_out`.
- [ ] **Step 4:** Both suites pass.
- [ ] **Step 5:** Commit `feat(fragment): per-cell chemistry in tracked fragments, co-op queries, flood_height`.

---

### Task 6: Showing per-cell state

**Files:** Modify `voxel_fragment.cpp`, `voxel_terrain.gdshaderinc`, `voxel_chemistry.h` (comment), `voxel_world.cpp` (bindings). Test: `tests/run_tests.gd`.

**Interfaces — Produces:** `VoxelFragment.get_vertex_chemistry() -> PackedByteArray` (test hook, RGBA8 per vertex). Removes `get_chem_color()` and the `chem_instance` instance uniform.

- [ ] **Step 1: Failing test:** light one end of a long fragment; within 2 s some vertices at that end have B > 0 and every vertex at the far end has B == 0; a resting fragment's bytes do not change over 2 s.
- [ ] **Step 2:** Suite fails on the missing method.
- [ ] **Step 3:** Write `ARRAY_CUSTOM0` (RGBA8 unorm) at upload from each vertex's nearest solid sample; every 0.5 s, for fragments with active cells, rewrite the attribute region in place as `upload_chunk` does. Shader: under `VOXEL_FRAGMENT`, a varying from `CUSTOM0` replaces `chem_instance`.
- [ ] **Step 4:** Both suites pass. Run the demo windowed once, light a torn log and confirm the fire shows only where it burns; record a screenshot path in the commit body.
- [ ] **Step 5:** Commit `feat(fragment): per-vertex chemistry look`.

---

### Task 7: Demo

**Files:** Modify `demo/voxel_grab.gd`, `demo/voxel_tools.gd`, `demo/bomb.gd`, `demo/beauty_shot.gd` only if it uses removed API. Test: `demo_checks()` in `tests/run_tests.gd`.

- [ ] **Step 1: Failing tests:** aiming the dig tool at a loose chunk lowers its volume; a bomb next to a loose chunk lowers its volume; cutting a loose chunk adds one to `_loose`; a burnt-out chunk's body is freed (existing check stays).
- [ ] **Step 2:** Suite fails.
- [ ] **Step 3:** `voxel_grab.gd` uses `update_body` instead of a `CollisionShape3D`, updates body mass from `get_volume() * 8.0` (minimum 1), tracks split pieces at the parent's transform and velocity, drops `_show_chem`. Tools pick loose chunks with a `PICK_LAYER` ray and dig the nearer hit; the bomb loops `get_fragments_in`. Do not touch `demo/main.tscn`.
- [ ] **Step 4:** Both suites pass.
- [ ] **Step 5:** Commit `feat(demo): dig, bomb and burn loose chunks`.

---

### Task 8: BondServer.refresh_parts (tk-building-engine, branch `refresh-parts`)

**Files:** Modify `native/src/bond_server.{h,cpp}`, `addons/tk_build/README.md`. Test: `tests/test_bond.gd`, `tests/test_articulation.gd`.

**Interfaces — Produces:** `BondServer.refresh_parts(parts: Array) -> int` (assemblies refreshed).

- [ ] **Step 1: Failing tests:** after a part's box shape is replaced by two smaller boxes and its mass halved, then `refresh_parts([part])`: the island's shape count, mass and centre of mass match; `part_from_hit` maps every shape to a live part; velocity kept within 1 % on a moving 100-part build; one call with 10 parts of one build returns 1; a lone, unbonded part returns 0 and is untouched. In `test_articulation.gd`: a motored hub still turns, and its joint count is unchanged, after refreshing a part of its island.
- [ ] **Step 2:** `native/build.sh`, then both tests. Expected: FAIL, unknown method.
- [ ] **Step 3:** Implement: group by assembly; off-space once; remove owners whose owner object is the part; re-add as `absorb` does; `flush_mass`; `aabb_ready = false`; restore space and velocities. If the joint test fails because the body left the space, rebuild that island's joints with `drop_joints_to` and `make_joints`.
- [ ] **Step 4:** All tk tests listed in its README pass.
- [ ] **Step 5:** Commit in that repo: `feat(bond): refresh_parts re-copies shapes of changed parts`.

---

### Task 9: Benchmark and docs

**Files:** Modify `benchmarks/bench_core.gd`, `benchmarks/bench_render.gd`, `benchmarks/README.md`, `addons/dk_voxel/README.md`, and the superseded Fragments section of `docs/superpowers/specs/2026-11-26-chemistry-design.md` (one line pointing to the new spec).

- [ ] **Step 1:** Add a fragments phase to both benchmarks: one `RigidBody3D` carrying the boxes of 300 2 m fragments (its own compound, no tk dependency), tracked through child nodes. Cases and targets from the spec:
  - 300 at rest: ≤ 0.2 ms main thread a frame, ≤ 1 ms tick
  - 30 burning, body moving: ≤ 2 ms added main-thread p99, tick ≤ 50 ms
  - 10 carves a second: ≤ 2 ms added main-thread p99, hole in mesh and collision ≤ 100 ms
  - rain over all 300: tick ≤ 100 ms; tick and `chem_bytes` reported
- [ ] **Step 2:** Run `bench_core.gd` headless and `bench_render.gd` windowed, three runs each. Each row prints target, value and met/missed.
- [ ] **Step 3:** Write the results in `benchmarks/README.md` with the machine named. A missed target is written as missed, with its measured source.
- [ ] **Step 4:** Rewrite the README's Tearing and Fragments sections (carving, splits, `update_body`, contacts, `flood_height`, co-op queries, `DKV_CHEM_CONTACT` in *Adding a state*), and list the limits: stepped collision on round pieces, no anchoring in `BondServer`, no networking, storage per active chunk.
- [ ] **Step 5:** Both suites pass. Commit `docs(fragment): benchmarks, README`.
