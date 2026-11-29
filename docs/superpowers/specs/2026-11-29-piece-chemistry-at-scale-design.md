# Chemistry on 1,000 torn pieces: design

Source: `flooded_city_tower_gdd.md` section 3 option 3, and the misses in `benchmarks/README.md`, "Live fragments".
Items marked **(my call)** were filled in by the author and are open to correction.

## Intent

Every welded piece of a tower or vehicle must burn, soak, freeze and conduct cell by cell during a siege. The
feature exists (`2026-11-28-live-fragments-design.md`) but misses its targets by up to 90 times. The user chose a
target of 1,000 pieces and approach B below. The user approved the targets and the calls below, and asked for fire on tilted
pieces to climb toward the world's up.

## What was measured

A scratch benchmark of the Godot-free core on this M1; nothing in the repo was changed.

| Case | Today | Where it goes |
|---|---|---|
| 300 at rest | 0.43 ms | per-piece setup |
| 300, 30 lit, moving | 45 ms | over 90% contact pass: pairs found again in each of 5 passes, a lock per voxel |
| 300 under rain | 3.9 s (9.4 s in Godot) | about 85% each piece scanning the whole rain box |
| 300 at rest + 1,400 burning terrain cells | 450 ms | every active terrain cell tested against every piece |
| 1,000 at rest | 3.0 ms | per-piece setup |
| 1,000, 300 lit, moving | 420 ms | not profiled; presumably the contact pass |

- 300 pieces hold about 10,200 solid cells. The rules are not the cost.
- The README names `copy_voxels` for rain. The profile does not support that; this work corrects it.
- Each active piece holds 99 KB for about 34 cells.
- The demo scene's 188 and 770 ms ticks are probably the terrain case. They have not been profiled.
- Ticks always advance 0.1 s, so a late simulation runs in slow motion. The thread also waits a full period after
  its work, and fills the shader cube at 10 Hz though it is uploaded at 2 Hz. At rest the period is 125 ms.
- The main thread re-derives every active piece's state each frame. Rain over 300 costs 2.8 ms p99.
- A burning piece held under `flood_height` for 3 s keeps all its cells lit: `soak` returns early because a
  piece's `water_id` is -1. This breaks goal 6 of the live-fragments design.

## Goals

1. Meet the targets below at 1,000 pieces, with four viewers and 10 Hz held.
2. Keep the rule files' formulas and gates.
3. Same results whatever the thread count, bit for bit.
4. A burning piece below the flood goes out.
   Fire on a tilted piece climbs toward the world's up.
5. A benchmark that shows each of these, and a README that states the causes correctly.

## Non-goals

- 3,000 or more pieces. Networking. GPU simulation (the host needs results on the CPU and may run headless).
- Rewriting terrain chemistry storage.
- `tk_build` changes. Chemistry does not need BondServer: unbonded touching pieces also exchange heat. Its default
  `max_parts` is 1,000 per build, so the game raises it for a larger single build.

## Anti-goals

- Slower terrain chemistry when no piece exists.
- Meeting a target by simulating fewer cells, fewer passes or a lower rate than asked.
- The main thread waiting on a tick.
- Changing the GDScript API, saves or the rule-file macros.

## Constraints

Godot 4.7, godot-cpp, C++17. Core stays Godot-free and covered by `selftest`. `-ffp-contract=off` stays.
`selftest` and `tests/run_tests.gd` keep passing.

## Approaches

The user picked B.

- A. Trim in place: clamp, cull, remembered contacts. Smallest, but keeps 99 KB per active piece and the hashed
  neighbour lookups; likely too tight for 1,000.
- **B. Compact pieces (chosen).** A, plus a small flat grid per piece, stepped on several threads. Terrain storage
  and rule files stay.
- C. One graph of all solid cells. Fastest at 3,000+, but rewrites every rule and rebuilds links on every carve,
  split and shift.

## Design

### Elements and terrain culling

- A bounded `Sim` clamps an element's cell range, and the chunks it roots, to its own volume. The terrain is not
  clamped when endless.
- A piece is stepped for an element only when its box overlaps the element's, as today.
- Contacts with terrain consider only active terrain cells in chunks the piece's grown box overlaps, found through
  the terrain `Sim`'s existing chunk map, then through the cell's own position.

### Compact piece storage

- `Sim` gains a bounded form: one flat array over the core's solid bounds, holding the voxels, fields and
  `dv`. A neighbour is an index step, and anything outside the array is air. The public `Sim` interface that rules use does not change.
- Field storage exists only while the piece has active cells. A 2 m piece needs about 12 KB.
- Voxels are copied in one locked read when the core's version changes, not every tick. Every write to a core's
  volume must bump that version. Today `dig` and `split` do; the chemistry path (`voxel_world.cpp:1384`, which calls
  `apply_cells` on the core's volume directly) does not.
- Active cells keep their order of activation, so a one-chunk piece visits cells as it does today.

### Contacts

- For each pair of nearby bodies, the list of touching cells is kept: each entry names the two cells and which
  side's probe found it. An entry is used in a pass only when the probing cell is active, which is today's rule.
- The list is built for the pair's whole touching surface, the first time either side has active cells near it.
- It stays valid while neither core's version changed and no corner of the smaller box has moved more than 5 mm
  relative to the other body since the list was **built** (not since the last tick, so slow drift cannot add up).
  A build moving as one keeps its lists. **(my call: 5 mm, 1% of a cell.)**
- Terrain needs a change stamp per chunk inside `Volume`, bumped by edits, transitions and fills. Piece-to-terrain
  lists also key on the stamps of the chunks they read.
- Probes read per-tick voxel copies, taken with one lock per chunk, never `Volume::get` per voxel.
- The five passes reuse the lists and refresh only the active state. Pair order stays canonical, as today.
- Nearby pairs come from a spatial grid of boxes. At rest nothing is paired.

### Threads

- The chemistry thread plus helpers, at most 3 and never more than half the cores. **(my call)**
- Parallel per piece: begin, rules, contact `after`, end. Parallel per pair: evaluating contacts. Writes are merged
  in canonical order and applied per target piece, so no thread touches another's piece.
- The shared cell cap: when the cells that could become active fit in it, pieces begin in parallel. Otherwise the
  existing nearest-first sequential path runs.
- Helpers start and stop with the chemistry thread. With no helpers (2 cores or fewer), everything runs inline.

### Time

- The thread waits to a deadline, so work under a period does not stretch it.
- `dt` is the real time since the last tick, limited to twice the period (0.2 s at 10 Hz). Beyond that, time is
  lost rather than rules becoming unstable. **(my call)**

### Snapshot and main thread

- Each piece's mean state and burning flag are computed on the chemistry thread.
- The main thread reads them once per new snapshot, not per frame. Fragment cells are handed over flat per piece,
  with the same lookups behind `get_chemistry`, `tear_sphere`, splits and merges.
- Poses are published under one lock a frame, changed ones only.
- The shader cube is filled at the 2 Hz it is uploaded. It is still filled at once for a new cube or generation and
  cleared at once when nobody watches.
- The 2 Hz vertex updates are spread over frames within a budget.

### Flood

- `soak` runs when the `Sim` has a water id **or** an outside-water hook. It stays limited to stirred cells, so a
  submerged floor at rest still costs nothing.
- The hook is set only for a piece whose box reaches the flood plane or terrain water, so dry pieces pay no lookup.

### Fire climbs world up

- Fire's extra reach is the offset (0, 2, 0) in the piece's own frame today. It becomes `Sim::up_cell`: of the lattice
  offsets with squared length 3 to 6 (so never one of the 18 the rule already covers), the one closest in direction
  to the world's up in that `Sim`'s frame. Ties go to the first in a fixed list. **(my call)**
- An upright piece and an unrotated world get (0, 2, 0), so they behave exactly as today.
- The world's up in terrain space is always published, not only with a flood. Each stepped piece turns it into its own
  frame once a tick. The terrain `Sim` uses it too, so a rotated `VoxelWorld` is right as well.

## Testing

- Compact against sparse: the sparse `Sim` stays for terrain, so `selftest` runs the same piece through both
  (fire, charge, wetness, melting, carving between ticks) and compares every field, within 1e-4.
- Contact lists: a fresh list equals what `probe_contact` finds today. A build that moves rigidly keeps its lists. A
  pair drifting 1 mm a tick gets a fresh list once past 5 mm, and a gap that opens stops conducting. A carved piece,
  a piece burned by transitions and edited terrain under a resting piece each get a fresh list on the next tick.
- 1 against 4 threads: bit-identical fields and transitions, including when the cap is hit.
- A burning piece sinking below `flood_height` goes out; one above does not. Both with and without a water id.
- A column lit at its low end burns to the top lying at 0, 45, 90 and 180 degrees, and a fire lit mid-column on an
  upside-down piece reaches the world-top end first. Upright results are unchanged.
- An element far larger than a piece writes exactly the cells it writes today.
- Time: a tick forced late advances by the real time, up to the limit. Existing suites pass.
- ThreadSanitizer run of `selftest`.

## Benchmark and targets

`bench_core.gd` gains the 1,000-piece phase and keeps the 300-piece rows for comparison. Four viewers are active in
it. On the Mac mini M1; ticks are p95 over at least 20 ticks, or the row is marked missed or unmeasured.

| Case, 1,000 tracked pieces | Target |
|---|---|
| At rest | tick ≤ 1 ms |
| 300 burning, body moving | tick ≤ 50 ms, main thread ≤ 2 ms added p99 |
| Rain over all 1,000 | tick ≤ 50 ms, main thread ≤ 2 ms added p99 |
| Each of the above with 1,400 burning terrain cells | same targets, after subtracting the terrain-only tick |
| All of the above | period within 100 to 110 ms |

- The terrain-only tick is the same fire with no pieces, reported in its own row: terrain's own rules are not changed
  here, so their cost is not charged to the pieces.
- `bench_render.gd` runs as before. Its demo-scene tick is profiled first; if terrain culling does not explain the
  188 and 770 ms, that is reported with its cause, and the design comes back to the user.
- Frame targets are judged only in a windowed run. Headless rows say so, as today.
- The old 300-piece gates must also pass, including the 10-carves row that passes today.

## Left to the builder

File split, the grid's exact layout, the helper pool's shape, pair grid cell size, vertex update budget, snapshot
buffer layout, and the order of work. Suggested order: profile the demo scene, clamp and cull, flood, fire's up, compact
storage, contacts, threads, time, snapshot.
