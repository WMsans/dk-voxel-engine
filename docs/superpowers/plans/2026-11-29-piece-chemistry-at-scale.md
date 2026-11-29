# Piece Chemistry at Scale Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Per-cell chemistry on 1,000 torn pieces inside the design's targets, with the flood and tilted-fire fixes.

**Architecture:** The rules keep their `Sim` interface. A piece's `Sim` gets a bounded flat-array form; elements and terrain contacts are limited to the piece's box; touching-cell lists are kept until a pair shifts 5 mm; pieces step on a small thread pool with canonical merging. The snapshot carries ready-made summaries so the main thread works per tick, not per frame.

**Tech Stack:** Godot 4.7, godot-cpp, C++17, Jolt, SCons.

**Spec:** `docs/superpowers/specs/2026-11-29-piece-chemistry-at-scale-design.md`

## Global Constraints

- Core (`FragmentCore`, `Sim`, `SimSet`, rules and the new files under `core/chemistry/`) includes no Godot header and is built by `scons selftest`.
- Rule formulas, gates and the `DKV_CHEM_*` macros do not change. GDScript API and saves do not change. `DEMO_WORLD_HASH` stays the same.
- Terrain chemistry with no pieces gives the same results and is not slower.
- Results are bit-identical whatever the thread count.
- The main thread never waits on a tick, except where it joins the thread today (reset, free).
- No target is met by simulating fewer cells, fewer passes or a lower rate.
- `-ffp-contract=off` stays.
- Values: contact tolerance 5 mm; at most 3 helpers and never more than half the cores; `dt` at most 2 periods; cube filled at 2 Hz.
- Every task ends with both suites green: `./build.sh --test` (from `addons/dk_voxel`) and `godot --headless --path . -s tests/run_tests.gd` (from the repo root).
- Work on branch `piece-chemistry-scale`, not `main`.

## Review Focus

1. `reset()`, or the world freed, while helpers are mid-tick: joins cleanly, no crash, nothing from the old world. → Task 7
2. A piece removed, re-tracked or carved to nothing while a contact list names it, and an id used again: no stale cell is read or written. → Task 6
3. A 16 m piece spanning several chunks, and one with holes: same results as today, storage freed at rest. → Task 5
4. A multi-second hitch, or chemistry disabled and enabled again: no jump, no burst of catch-up ticks. → Task 8
5. A moved and rotated `VoxelWorld` with a scaled body: flood and fire's up follow the global y. → Tasks 3, 4

## File Structure

| File | Responsibility |
|---|---|
| `src/core/chemistry/sim.{h,cpp}` | Sparse form (terrain), bounded flat form (pieces), element clamp, `up_cell` |
| `src/core/chemistry/contact_cache.{h,cpp}` (new) | Touching-cell lists, drift test, box grid for nearby pairs |
| `src/core/chemistry/tick_pool.{h,cpp}` (new) | Helper threads for a tick |
| `src/core/chemistry/sim_set.{h,cpp}` | Tick order, piece setup, contact pass over the lists |
| `src/core/fragment_core.*`, `voxel_volume.*` | Version on every core write; a stamp per terrain chunk |
| `src/core/voxel_chemistry.*`, `voxel_world.cpp`, `voxel_fragment.cpp` | Thread loop, snapshot, main-thread work |
| `SConscript`, `SConstruct` | New sources, through `chem_sources` |

Paths are relative to `addons/dk_voxel/` unless they start with `tests/` or `benchmarks/`.

---

### Task 1: Benchmark first, and profile the demo scene

**Files:**
- Modify: `benchmarks/bench_core.gd`, `benchmarks/bench_lib.gd`

**Interfaces:**
- Produces: rows named `pieces 1000 <at rest|burning moving|rain>` each with and without ` + terrain fire`, plus `terrain fire only`. Fields: `tick_p50_ms`, `tick_p95_ms`, `tick_period_ms`, `added_frame_p99_ms`, `stepped`, `burning`, `terrain_cells`, and `met_*`.
- Produces: `--only=pieces` argument that runs this phase alone.

- [ ] **Step 1: Add the phase.** 10 layers of the existing 10×10 grid (2.5 m apart) from a 24×26×24 m wood block in a `Vector3i(16, 8, 16)` world; four `VoxelViewer`s with `chemistry_distance` 40 around the pieces; 300 lit; a wooden floor patch of about 1,400 burning cells for the terrain rows. Fire elements must reach only their target: after lighting, fail the run unless 300 ± 10 pieces burn and 1,400 ± 10% terrain cells are active. Wait on 20 ticks, with a timeout that marks the row `unmeasured`.
- [ ] **Step 2: Record the verdicts.** `met_tick` = p95 (minus the `terrain fire only` p95 in ` + terrain fire` rows) ≤ 1 ms at rest, ≤ 50 ms otherwise; `met_period` = p50 within 100 to 110 ms; `met_frame` ≤ 2 ms added p99, `headless` when there is no window. Fewer than 20 ticks is never a pass.
- [ ] **Step 3: Run and keep the baseline.** `godot --headless --path . -s benchmarks/bench_core.gd -- --only=pieces`. Expected: rows recorded, targets missed or `unmeasured`.
- [ ] **Step 4: Profile the demo scene.** Run `bench_render.gd -- --profile=procedural` headless, and `sample <pid> 5` during its burning window. Write the top frames to the task report. **Stop and report to the user if `find_pairs` over terrain cells is not the largest part of the tick.**
- [ ] **Step 5: Commit** `feat(bench): 1,000 pieces, four viewers, terrain fire`.

### Task 2: Clamp elements and limit terrain contacts

**Files:**
- Modify: `src/core/chemistry/sim.{h,cpp}`, `src/core/chemistry/sim_set.cpp`
- Test: `src/selftest.cpp` (SimSet block)

**Interfaces:**
- Produces: `template <class F> void Sim::each_stored_in(const int lo[3], const int hi[3], F &&f) const` — stored cells in an inclusive cell box, walking only the chunks it touches.

- [ ] **Step 1: Failing tests.**

```cpp
{ // an element far larger than a piece writes exactly the piece's solid cells, and costs its own size
	// 300 cubes (2 m), one BOX element half {22,6,22}, wetness 1, all inside: 5 ticks
	for (const auto &c : solid_cells(*core)) CHECK(set.fragment(1)->field(c[0], c[1], c[2], chem::F_wetness) > 0, "a covered cell stayed dry");
	CHECK(active == solid, "%zu active cells, %zu solid", active, solid);
	CHECK(ms < 400, "rain over 300 pieces took %.0f ms a tick", ms); // 3,900 before
}
{ // small elements still take the centre cell: half {0.05}, centre in a solid cell of a piece -> that cell only
	CHECK(written == 1, "%d cells written", written);
}
{ // 300 pieces at rest over 1,400 active terrain cells that touch none of them
	CHECK(added_ms < 20, "resting pieces added %.1f ms to a terrain fire", added_ms); // 450 before
}
```

- [ ] **Step 2: Run** `./build.sh --test`. Expected: the two timing checks FAIL.
- [ ] **Step 3: Implement the clamp.** In `copy_voxels` and `write_element`, when `vol.bounded`, intersect the element's range with the volume's cells. The "covers no cell centre" fallback must stay as today: when the clamped scan writes nothing and the element's centre cell is in the volume, decide it with the unclamped scan.
- [ ] **Step 4: Implement the terrain limit.** `find_pairs` with the terrain as `A` visits `each_stored_in` over the piece's grown box instead of the whole active map; the other pair lists use the same box test. Pair results must be identical.
- [ ] **Step 5: Run both suites.** Expected: PASS.
- [ ] **Step 6: Commit** `perf(chem): elements and terrain contacts stay inside a piece's box`.

### Task 3: The flood puts pieces out

**Files:**
- Modify: `src/core/chemistry/rules/20_wetness.cpp`, `src/core/chemistry/sim_set.cpp`
- Test: `src/selftest.cpp`, `tests/run_tests.gd`

- [ ] **Step 1: Failing tests.**

```cpp
for (int water : {-1, 9}) { // lit 2 m ball at y = 16, flood at y = 30 after 2.5 s, then 3 s more
	CHECK(burning_before > 0, "nothing burned");
	CHECK(burning_after == 0, "%d cells burn under the flood (water id %d)", burning_after, water);
}
// the same ball with the flood at y = 10: CHECK(burning_after > 0)
// a resting piece under the flood for 10 ticks: CHECK(set.stepped_fragments() == 0)
```

```gdscript
# fragchem: on a world moved by (0, 30, 0) and turned 90 degrees, a burning piece on a body scaled by 2 goes out
# once flood_height (global y) is above it, and keeps burning while flood_height is below it.
check(not frag.is_burning(), "fragchem: the flood puts a piece out on a moved, turned world")
```

- [ ] **Step 2: Run.** Expected: FAIL, cells still burn.
- [ ] **Step 3: Implement.** `soak` returns early only when `water_id < 0 && !sim.outside_water`. `SimSet` sets a piece's `outside_water` only when its box reaches the flood plane or a terrain chunk holding water; otherwise null.
- [ ] **Step 4: Run both suites.** Expected: PASS.
- [ ] **Step 5: Commit** `fix(chem): pieces below the flood soak and go out`.

### Task 4: Fire climbs world up

**Files:**
- Modify: `src/core/chemistry/sim.{h,cpp}`, `rules/30_fire.cpp`, `sim_set.{h,cpp}`, `src/core/voxel_chemistry.{h,cpp}`, `src/core/voxel_world.cpp`
- Test: `src/selftest.cpp`, `tests/run_tests.gd`

**Interfaces:**
- Produces: `int Sim::up_cell[3] = {0, 2, 0}`; `void nearest_up_cell(Vec3 up, int out[3])` in `sim.h`; `void SimSet::set_up(Vec3 up)`; `void ChemState::set_up(const Vec3 &up)` (terrain-volume space).

- [ ] **Step 1: Failing tests.**

```cpp
int u[3];
chem::nearest_up_cell({0, 1, 0}, u);   // 0, 2, 0
chem::nearest_up_cell({0, -1, 0}, u);  // 0, -2, 0
chem::nearest_up_cell({1, 1, 0}, u);   // squared length 3..6, dot(normalised, up) >= 0.94
// 200 random ups: squared length in [3, 6], never one of the 18 radiant offsets, dot >= 0.85
// a 1x1x20 column lit at one end burns to the far end at 0, 45, 90, 180 degrees
// a column lit at its middle on a piece turned 180: the world-top end lights before the world-bottom end
// upright column: cell-by-cell burn equals the run before this task, every tick
```

- [ ] **Step 2: Run.** Expected: FAIL to compile, `nearest_up_cell` missing.
- [ ] **Step 3: Implement.** Candidates are all integer offsets with squared length 3 to 6, in x, y, z loop order from -2; keep the first strictly larger dot with the normalised up; a zero-length up gives (0, 2, 0). `RADIANT` keeps its 18 offsets and `fire` appends `sim.up_cell` as the last one. `SimSet` turns the up into each stepped piece's frame once a tick; the terrain `Sim` uses it as is.
- [ ] **Step 4: Publish it.** `chem_process` calls `set_up(gx().basis.inverse().xform(Vector3(0, 1, 0)))` every frame; the handoff happens only when it changed, as `set_flood` does. In `run_tests.gd`: on a world turned 180 degrees about x, a mid-lit piece burns toward global up first.
- [ ] **Step 5: Run both suites, then commit** `fix(chem): fire on a tilted piece climbs world up`.

### Task 5: Compact piece storage

**Files:**
- Modify: `src/core/chemistry/sim.{h,cpp}`, `src/core/fragment_core.{h,cpp}`, `src/core/voxel_world.cpp:1384`, `sim_set.cpp`
- Test: `src/selftest.cpp`

**Interfaces:**
- Produces: `Sim::Sim(float cell, const int size[3])`, the bounded form over cells `[0, size)`; `size_t Sim::bytes() const`.
- Produces: `EditResult FragmentCore::apply(const std::vector<chem::CellChange> &)`, which applies and, when changed, calls `rebuild_bounds()`.
- Produces: `uint64_t FragmentCore::copy(std::vector<Voxel> &out, int size[3]) const` — the version read **before** the voxels, so a racing write is copied again next tick rather than lost.
- Consumes: Task 2's `each_stored_in` (both forms), Task 4's `up_cell`.

- [ ] **Step 1: Failing tests.**

```cpp
// For fire, charge, rain, melting and "dig between ticks": the same one-chunk piece through Sim(cell) and
// Sim(cell, size), 60 ticks, transitions applied every tick:
CHECK(max_diff <= 1e-4f, "%s: compact differs by %g", name, max_diff);
CHECK(same_transitions, "%s: transitions differ", name);
// the same for a 16 x 2 x 16 m slab with a hole (several chunks)
CHECK(sim.bytes() <= 20 * 1024, "a 2 m piece holds %zu bytes", sim.bytes());
// after it settles: CHECK(sim.bytes() < 1024)
// FragmentCore::apply removing a corner cell: bounds().version grows, and the next tick reads that cell as air
```

- [ ] **Step 2: Run.** Expected: FAIL to compile.
- [ ] **Step 3: Implement the bounded form** behind the same public interface (`each_active`, `neighbor`, `activate`, `field`, `each_stored`, `each_stored_in`, `each_cell`, caps, seeds, `removing`). One flat array of voxels, fields, `dv` and an active flag; index `x + nx * (y + ny * z)`; outside is air. The active list keeps activation order. Fields are allocated on the first activation and freed when no cell is active.
- [ ] **Step 4: Use it for pieces.** `SimSet::put` builds `Sim(cell, size)` from `bounds().hi + 1`. Voxels are copied only when the version changed. `voxel_world.cpp:1384` calls `core->apply`.
- [ ] **Step 5: Run both suites, then commit** `perf(chem): a flat grid per piece`.

### Task 6: Contact lists that last

**Files:**
- Create: `src/core/chemistry/contact_cache.{h,cpp}`
- Modify: `sim_set.{h,cpp}`, `src/core/voxel_volume.{h,cpp}`, `SConscript`
- Test: `src/selftest.cpp`

**Interfaces:**
- Produces: `uint64_t Volume::chunk_stamp(int cx, int cy, int cz) const` — 0 when missing; drawn from one growing per-volume counter on every fill, edit, `apply_cells` and removal.
- Produces: `struct ContactEntry { int a[3], b[3]; uint8_t probe; }` (bit 0: A's cell probed, bit 1: B's); `float pair_drift(const Pose &built, const Pose &now, Vec3 lo, Vec3 hi)` — the largest corner displacement, metres; `class ContactCache` with `list(...)`, `drop(int body)`, `size_t builds() const`; `class BoxGrid` with `pairs(const std::vector<Aabb> &) -> std::vector<std::pair<int,int>>`, sorted.
- Consumes: Task 5's voxel copies.

- [ ] **Step 1: Failing tests.**

```cpp
// a fresh list at odd rotations (the poses of the existing order-independence test) holds exactly the pairs
// probe_contact finds from every surface cell of either side, with the right probe bits
// 10 welded cubes moved rigidly 50 ticks (0.2 m a tick, 5 degrees a tick, 300 m from the origin): builds() stays 9
// a pair drifting 1 mm a tick: rebuilt on the first tick past 5 mm, never before; once 0.5 m apart, no heat crosses
// carved piece, piece changed by FragmentCore::apply, terrain dug under a resting piece: rebuilt on the next tick
// remove(id), then put(id) with another shape: no cell outside the new shape is written (run under ASan too)
// BoxGrid::pairs equals the all-pairs overlap test for 1,000 random boxes
// existing contact, charge-chain (0.3 s for 10 bars), gap and order-independence tests still pass unchanged
```

- [ ] **Step 2: Run.** Expected: FAIL to compile.
- [ ] **Step 3: Implement the cache.** A list is keyed by the two bodies' ids and valid while both versions (or, for terrain, the stamps of the chunks its box touches) match and `pair_drift` from the poses it was **built** at is ≤ 0.005. It covers the whole touching surface and is built the first time either side has an active cell in the other's grown box. Probes read Task 5's copies and terrain chunks copied once per tick. Lists unused for 100 ticks are dropped.
- [ ] **Step 4: Rewrite the contact pass on it.** An entry is evaluated in a pass only when a probing cell (per its bits) is active, so targets and sources are today's. Sort once, with today's world-position key. Keep the epsilon rule, the late `begin`, the seeds and the cap exactly as they are.
- [ ] **Step 5: Cut the rest cost.** Zones, elements, hook and up are set up only for pieces that will step. Element overlap runs against boxes made from the piece's local solid bounds turned into 8 corners, recomputed only when the pose or version changed. The nearest-first sort runs only when the cap can bind.
- [ ] **Step 6: Check.** `./build.sh --test` prints 1,000 at rest; expected ≤ 1 ms a tick. Run both suites. Commit `perf(chem): contact lists kept until a pair shifts`.

### Task 7: Threads

**Files:**
- Create: `src/core/chemistry/tick_pool.{h,cpp}`
- Modify: `sim_set.{h,cpp}`, `voxel_chemistry.cpp`, `SConscript`
- Test: `src/selftest.cpp`, `tests/run_tests.gd`

**Interfaces:**
- Produces: `class TickPool { explicit TickPool(int helpers); void run(int n, const std::function<void(int)> &f); }` — calls `f(0..n-1)`, returns when all are done, inline with 0 helpers; `int default_helpers()` = `min(3, hardware_concurrency() / 2)`, 0 on 2 cores or fewer; `void SimSet::set_helpers(int n)`, default 0.

- [ ] **Step 1: Failing tests.**

```cpp
// 200 pieces: fire + rain + charge + carving, 40 ticks, helpers 0 and 3, cell_cap 0 and 3000 (binding):
CHECK(fields_equal_bitwise, "thread count changed a field");
CHECK(transitions_equal, "thread count changed the transitions");
// TickPool: run(0), run(1), run(1000) twice; every index exactly once; destroyed right after a run
```

```gdscript
# reset() 20 times, then free the world, while 100 burning pieces are tracked: no error, and no signal after the reset
```

- [ ] **Step 2: Run.** Expected: FAIL to compile.
- [ ] **Step 3: Implement.** Parallel per piece: begin, rules, contact `after`, end. Parallel over contact entries in fixed blocks, each with its own output, merged in entry order. Writes are grouped by target piece and applied in parallel; the terrain's on one thread. When the cells that could become active (sum of solid cells of pieces that will step, plus terrain's) exceed the cap left, begin runs sequentially as today. `ChemState::start` sets `default_helpers()`; `stop` joins them.
- [ ] **Step 4: ThreadSanitizer.** Build the `selftest` sources with `clang++ -std=c++17 -O1 -g -ffp-contract=off -fsanitize=thread -pthread -Isrc -Ibuild/gen`, run it. Expected: no `WARNING: ThreadSanitizer`.
- [ ] **Step 5: Run both suites, then commit** `perf(chem): pieces step on a small pool`.

### Task 8: Real time, and the cube at 2 Hz

**Files:**
- Modify: `src/core/voxel_chemistry.{h,cpp}`
- Test: `src/selftest.cpp`, `tests/run_tests.gd`

**Interfaces:**
- Produces: `float tick_dt(double elapsed, double period)` in `chem.h`: elapsed limited to `[0, 2 * period]`.
- Produces: `get_stats().chem_dt`, the last tick's `dt`.

- [ ] **Step 1: Failing tests.** `tick_dt(0.1, 0.1) == 0.1f`, `tick_dt(0.15, 0.1) == 0.15f`, `tick_dt(5, 0.1) == 0.2f`, `tick_dt(-1, 0.1) == 0`. In `run_tests.gd`: the main thread blocked for 2 s (`OS.delay_msec`) and `chemistry_enabled` off for 3 s then on: `chem_dt` never above 0.2, and over the next second 8 to 12 ticks run.
- [ ] **Step 2: Run.** Expected: FAIL.
- [ ] **Step 3: Implement.** `wait_until` a deadline that advances by one period and is set to now when already past, so late ticks never queue. `fill_snapshot` fills the cube at 2 Hz, and at once on a new generation, cube position or side, or empty zones; between fills the snapshot says the cube is unchanged and the main thread keeps the one it has.
- [ ] **Step 4: Run both suites, then commit** `fix(chem): ticks keep real time; the cube fills as often as it uploads`.

### Task 9: Snapshot summaries and main-thread work

**Files:**
- Modify: `src/core/voxel_chemistry.{h,cpp}`, `src/core/voxel_world.cpp` (819, 963, 1028), `src/core/voxel_fragment.cpp` (65, 270)
- Test: `tests/run_tests.gd`

**Interfaces:**
- Produces: `struct Snapshot::Piece { std::vector<chem::SeedCell> cells; float temperature, wetness, charge, fire_strength, burn; bool burning; const chem::SeedCell *find(uint64_t key) const; }`, with `cells` sorted by `cell_key`; `std::unordered_map<int, Piece> Snapshot::pieces` replaces `fragment_cells`.
- Produces: `void ChemState::move_fragments(const std::vector<std::pair<int, Pose>> &)`, one lock.

- [ ] **Step 1: Tests.** Existing `fragchem` tests pin the values (mean state, burning, splits, merge, tear). Add: summaries equal means computed from `get_chemistry` at every solid cell of a half-burning piece, within 1 C and 0.01; a piece that goes quiet returns to rest values; after `reset()` nothing from the old world is read.
- [ ] **Step 2: Implement.** The thread fills `Piece` with today's `fill_fragment_state` arithmetic. `process_fragments` applies summaries only on a frame whose `take()` returned true, and publishes changed poses in one call. Vertex updates keep 2 Hz per piece but stop once 0.5 ms is spent in a frame, oldest first, at least one a frame.
- [ ] **Step 3: Run both suites, then commit** `perf(fragment): state per snapshot, not per frame`.

### Task 10: Measure and tell the truth

**Files:**
- Modify: `benchmarks/README.md`, `addons/dk_voxel/README.md`
- Create: `benchmarks/results/*.json` (three runs each)

- [ ] **Step 1: Run** `bench_core.gd` in full three times, and `bench_render.gd` three times, windowed if a window can open, else headless and said so. Expected: every 1,000-piece row and every old 300-piece row met, terrain rows without pieces within noise of the last recorded run.
- [ ] **Step 2: If a row misses**, profile it, record the cause, and report it to the user as missed. Do not change a target or a workload.
- [ ] **Step 3: Rewrite "Live fragments"** in `benchmarks/README.md` from the results. Correct the `copy_voxels` explanation to the measured one (each piece scanned the whole element). Document the flood, fire's up, `chem_dt` and the helper count in the addon README.
- [ ] **Step 4: Commit** `docs(chem): pieces at scale, measured`.
