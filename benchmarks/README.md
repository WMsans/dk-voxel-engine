# Benchmarks

```
godot --headless --path . -s benchmarks/bench_core.gd            # engine: generation, streaming, edits, queries
godot --headless --path . -s benchmarks/bench_core.gd -- --quick # fewer repetitions
godot --path . -s benchmarks/bench_render.gd                     # the demo scene, windowed: fps, GPU ms
godot --path . -s benchmarks/bench_render.gd -- --profile=level --frames=150 --resolution=1280x720
```

Each run prints a table and writes `benchmarks/results/<core|render>_<time>.json` with the machine info.

- `bench_lib.gd`: shared timing, percentile and result/JSON helpers, a window that waits for chemistry ticks
  and records the wall time between them, and the fragment rig both benches share (one compound body, a node per
  piece with its mesh and its hull or merged boxes, its shapes rewritten per carve).
- `bench_core.gd`: a bounded procedural world meshed with 1/2/4/8/default worker threads, the mini level,
  an endless world's first load (with and without far levels), a viewer flying at 10/30/100 m/s in fixed
  60 Hz steps, on a settled world: edit call cost and edit-to-remesh latency per tool, raycasts,
  `get_density` and glb tree voxelizing, the 300-piece live fragments phase (at rest, 30 burning while the
  body moves, 10 carves a second, rain over all 300), and the 1,000-piece phase across four viewers with and
  without a burning terrain patch (`--only=pieces` runs it alone: see Live fragments below). It sets
  `OS.low_processor_usage_mode_sleep_usec = 0`, because headless Godot otherwise sleeps 6.9 ms every frame.
- `bench_render.gd`: `demo/main.tscn` per profile, three fixed views under `full` (as shipped), `no_post`
  (no `CelEffect` pass) and `minimal` (also no SSAO, SSIL, glow, shadows, each only where the scene has
  it), then an orbit with streaming, then `play`: walking while digging at the tools' rate and bombing
  every 1.5 s, lighting the grove with the fire tool's element and circling a 6 m ring inside it while it
  burns, and a fly-mode sprint, with `frames_over_16.7ms`, and then the same live fragments phase's two frame
  rows in the real scene. Between the views and the orbit it measures the demo
  pond (the `--shot` views from `beauty_shot.gd`): shore, grazing and sun glint over it, and across, up and grazing up
  under it, each `full` and `dry` (no water drawn, no scene copy, no underwater look). The fixed views get a
  `dry` row too, since the pond is in them. The demo's `DynamicResolution` stays active, so
  every row records the `render_scale` it ran at, and `render_scale_min`, the lowest during its frames. VSync is off. A tiling window manager can override the
  window size; the size used is written to the results.

M1, 1080p, frame p99 in ms (`render_2026-11-20T12-31-41` before, `render_2026-11-20T13-59-14` after):

| | before | after | render scale |
|---|---|---|---|
| level views (full) | 25.6 / 29.3 / 26.9 | 10.9 / 14.7 / 11.8 | 1.0 |
| level orbit | 26.1 | 11.2 | 1.0 |
| level play walk+dig / fly | (not measured) | 15.8 / 14.4 | 1.0 |
| procedural views (full) | 36.0 / 34.1 / 34.9 | 15.6 / 15.5 / 15.3 | 0.75–0.85 |
| procedural orbit | 44.5 | 17.0 | 0.7 |
| procedural play walk+dig / fly | (not measured) | 15.9 / 15.3 | 0.7 |

Without dynamic resolution the procedural views are 17.9 / 16.3 ms p50 (10 km view distance, ~3.1 M
triangles); the level profile never leaves native resolution.

The extension only ships a `template_debug` build, so numbers are for that build.

Fire phase (`render_2026-11-26T17-44-34`):

| | p50 | p99 | render scale |
|---|---|---|---|
| level play fire | 12.3 | 14.0 | 1.0 |
| procedural play fire | 12.2 | 22.0 | 0.7 |

The grove fire covers the five trees and the grass at their feet in the procedural profile, and the planted
tree in the level profile. The player moves around a 6 m ring inside the grove at the 7 m/s walk speed, facing
along it, so the trees stay 5–17 m away and inside the 20 m `chemistry_distance` zone for the whole 10 s. The
fire is lit at ignition and burns out inside the 10 s; the row records the ring it actually traced
(`orbit_min_m` / `orbit_max_m`: 5.66–6.42 m here) and `burning_at_end`, the burning cells left at the end of
the 10 s (0 here, i.e. it burned out inside them). The script fails if the ring leaves 6 ± 0.5 m: the
glide pins the body to the ring, so the only expected drift is the body's collision response (0.76 m in the
recorded run, inside the band), and that band still catches a walk that drifts off it (the old tangent sign
swept 5.12–8.83 m, which a 3 m band accepted).

**The procedural target is still not met: 22.0 ms p99 with the grove burning, against 16.7.** The same run's
procedural orbit reads 23.1, walk+dig 23.6 and fly 21.3 (p50 12.2–13.6), so the machine tail again dominates
and the fire phase is not the worst row; the bounded level fire is 14.0. A back-to-back probe of only the fire
phase reads 18.2–20.3 ms p99 with chemistry and 16.7–17.4 with `chemistry_enabled = false` (p50 11.7–12.3
both). Before this fix wave the same probe read 19.5–23.1 with chemistry and 15.1–16.3 without, so the
chemistry-only tail is down by roughly 2–3 ms.

What changed in the fix wave:

- The 0.25 s transition batch is still applied a bounded 128 changes per frame, with one `terrain_edited` per
  batch. Its chunk version bumps are now queued: at most 8 chunks a frame, and a chunk waits 0.5 s between
  chemistry remeshes, so the batch's remesh and collision rebuild no longer land together. A queued change is
  delayed, never dropped; the suite asserts the final shape and the 8-chunk cap.
- The chemistry cube uploads at 2 Hz instead of on every changed 10 Hz snapshot, and reuses its staging
  `Image`s/byte arrays. It still uploads at once on a new cube or generation and clears at once when no
  viewer is watching. `get_chemistry` reads the latest snapshot, not the texture, so queries stay at 10 Hz.
- The residual is the full-cube upload (Godot has no partial 3D update) plus the machine's frame tail. The
  target is recorded as missed, not relabelled.

The earlier `ImageTexture3D.update()` instead of `create()` took an upload from 1.2 to 0.7 ms; the apply cap
removed the single 4.3 ms batch frame but did not move p99, which is why this wave budgets the remesh and
upload instead.

Water (`render_2026-11-27T11-24-02` and `T11-27-36`, level profile; procedural from `T11-13-45` and `T11-20-58`),
frame p50 / p99 in ms, two runs each:

| | full | dry | render scale |
|---|---|---|---|
| level water shore | 13.9 / 14.8–14.9 | 12.1 / 13.1–13.4 | 1.0 |
| level water grazing | 15.1 / 16.0 | 11.0–11.2 / 12.2–12.3 | 1.0 |
| level water sun (glint) | 15.5–15.6 / 16.5–16.7 | 13.2 / 14.2–14.3 | 1.0 |
| level underwater across | 14.8 / 16.0–16.1 | 12.6 / 13.5–13.6 | 1.0 |
| level underwater up | 12.3–12.4 / 13.5 | 9.3 / 10.5 | 1.0 |
| level underwater grazing | 13.8–13.9 / 14.8–15.0 | 11.0–11.2 / 12.3–12.4 | 1.0 |
| procedural water / underwater views (not up) | 13.0–13.1 / 17.5–18.0 | 11.7–12.4 / 17.2–18.5 | 0.7 (both) |

The level views meet the 16.7 ms p99 budget at render scale 1.0; the sun view is the tightest (16.41–16.70 over
six runs: also `T11-08-26`, before the `dry` rows and the dive settle, and `T11-51-20`, after fix round 1). The procedural profile sits at its 0.7 floor with and without water, so the water costs it no
resolution step; its p99 is the profile's own tail (dry is as high). Its underwater-up view has a 26–33 ms p99
tail with and without water (8.3 ms p50). Two changes paid for the budget: `CelEffect` writes the water's scene
copy as it writes its result (`VoxelSceneColorEffect.provide_copy`), saving the copy's own full-screen pass
(−0.42 ms on the sun view), and while the camera is under water `VoxelUnderwater` swaps the water to its unshaded
variant, whose output from below is the same (−1.5 to −3.4 ms on the underwater views).

Against `41f8450` (before water), level, interleaved A/B/A: `no_post` and `minimal` rows agree within ±0.1 ms p50,
which is the evidence of no regression. `full` with the pond in view costs 0.4–0.6 ms p50 more, the pond's water.
The `dry` rows (water hidden) read 0.2–0.4 ms below the old `full` but are not like for like (the bowl stays dug).
`play walk+dig` is +0.5–0.9 ms p50: the pond, 13 m from the spawn, is in view on part of the circling walk
(`water_in_view_frames` counts those frames).

Cel reflections of the scene (`CelEffect.reflections`), level profile, render scale 1.0, 1920×1018, frame p50 in ms,
off / march / Godot's own SSR (`ssr_enabled`, half resolution): the spawn view 15.4–15.5 / 15.6 / 17.5; a stage of
ice, crystal and gold filling half the screen 13.4–14.5 / 14.9–15.8 / 16.1–17.1. `tests/cel_reflection_check.gd`
(windowed) checks that they show the scene.

## Live fragments

`core_2026-11-29T21-45-18`, `T21-46-31`, `T21-47-43` (headless) and `render_2026-11-29T17-35-50`, `T17-42-00`,
`T17-47-56` (**windowed**, Metal 4.0, Apple M1 (Apple7), `1920×1018`, VSync off, `DynamicResolution` active)
on the Mac mini (Macmini9,1): Apple M1, 8 cores, 8 GB, macOS 26.4.1, Godot 4.7.2 `template_debug`. All six
runs completed. `bench_core.gd` runs headless (`met_frame = headless` on the 1,000-piece rows); `bench_render.gd`
opened a real window so its added frame times (`met_frame`) are measured against real rendered frames.
Baseline comparisons below use `core_2026-11-29T05-21-41`..`T05-24-07` and `render_2026-11-29T05-29-38`..`T05-37-55`
(300 pieces before this work) and `core_2026-11-29T10-17-54` (1,000-piece baseline).

The 300-piece phase, in both benches: 300 pieces of about 2 m torn from a wooden block, each tracked to its own
node under one `RigidBody3D` — the pieces as one compound, its shapes built from `get_collision_boxes()` (the
mesh's hull before a carve, the merged boxes after) — and the block taken away again, so the viewer's zone
holds the pieces and nothing else. `bench_core.gd` runs it in a bounded world with a 40 m zone; `bench_render.gd`
in the demo scene with a 30 m zone and the block 14 m from the camera. "Added" is against the same world or
view with the pieces absent. Targets are from `docs/superpowers/specs/2026-11-28-live-fragments-design.md` and
`docs/superpowers/specs/2026-11-29-piece-chemistry-at-scale-design.md`.

### 300 tracked pieces

`bench_core.gd`, headless, three runs (every target met; before: `core_2026-11-29T05-21-41`..`T05-24-07`):

| case | target | before | run 1 | run 2 | run 3 | |
|---|---|---|---|---|---|---|
| 300 at rest: added main thread, a frame | ≤ 0.2 ms | 0.039–0.040 | 0.046 | 0.047 | 0.047 | met |
| 300 at rest: the tick (p95) | ≤ 1 ms | 1.06–1.20 | 0.068 | 0.049 | 0.013 | met |
| 30 burning, body moving: added p99 | ≤ 2 ms | 0.67–0.68 | 0.088 | 0.079 | 0.080 | met |
| 30 burning, body moving: the tick (p95) | ≤ 50 ms | 48.0–54.5 | 2.74 | 2.68 | 2.68 | met |
| 10 carves a second: added p99 | ≤ 2 ms | 0.50–0.52 | 0.038 | 0.038 | 0.037 | met |
| 10 carves a second: hole in mesh & collision, p95 | ≤ 100 ms | 0.63 | 0.50 | 0.40 | 0.46 | met |
| rain over all 300: the tick (p95) | ≤ 100 ms | 9374–9377 | 39.25 | 39.04 | 39.31 | met |

`bench_render.gd`, windowed (`1920×1018`), level / procedural, three runs (bare p99 `11.34–13.43` ms level,
`21.28–21.42` ms procedural; before ticks from headless `render_2026-11-29T05-29-38`..`T05-37-55`):

| case | target | before tick | run 1 | run 2 | run 3 | |
|---|---|---|---|---|---|---|
| 30 burning, body moving: added p99 | ≤ 2 ms | — | -0.76 / 1.39 | -1.11 / 1.93 | -0.43 / 1.58 | met |
| 30 burning, body moving: the tick (p95) | ≤ 50 ms | 187–188 / 769–778 | 7.55 / 7.43 | 7.88 / 7.40 | 7.69 / 7.45 | met |
| 10 carves a second: added p99 | ≤ 2 ms | — | -0.92 / 1.05 | -0.62 / 1.02 | -0.57 / 0.76 | met |
| 10 carves a second: hole, p95 | ≤ 100 ms | 0.99–2.20 / 1.14–1.26 | 10.64 / 21.46 | 12.82 / 12.91 | 13.29 / 21.63 | met |

### 1,000 tracked pieces, four viewers, and terrain fire

In `bench_core.gd` (`--only=pieces`), 1,000 2 m wood pieces (10 layers of 10×10, 2.4–2.5 m apart) sit on one
compound `RigidBody3D` (stationary at rest and under rain; moving in the `burning moving` rows) inside four
`VoxelViewer`s (`chemistry_distance = 40`), with and without a 1,443-cell burning wooden floor patch underneath
(`pieces_tick_p95` subtracts `terrain fire only` p95 from the row's tick p95). Every tick row waits for 20 ticks;
before is `core_2026-11-29T10-17-54` (`unmeasured` rows had only 2–8 ticks inside the 25 s timeout):

| case (1,000 pieces) | target | before | run 1 | run 2 | run 3 | period p50 (ms) | added p99 (headless) | |
|---|---|---|---|---|---|---|---|---|
| at rest | ≤ 1 ms | 2.54 | 0.101 | 0.041 | 0.063 | 100.03 / 99.95 / 100.02 | 0.13 / 0.14 / 0.14 | tick met; period* |
| 300 burning, body moving | ≤ 50 ms | 607.6 | 12.00 | 12.04 | 12.44 | 100.04 / 100.02 / 100.08 | 0.52 / 0.52 / 0.53 | tick met; period met |
| rain over all 1,000 | ≤ 50 ms | 8267 (2 ticks) | 18.05 | 17.73 | 17.93 | 99.99 / 100.00 / 99.99 | 0.21 / 0.24 / 0.24 | tick met; period* |
| terrain fire only (1,443 cells) | — | 1.05 | 1.052 | 1.050 | 1.042 | 100.26 / 100.05 / 100.02 | 0.001–0.005 | baseline |
| at rest + terrain fire (added) | ≤ 1 ms | 2714 (8 ticks) | 0.049 | 0.065 | 0.079 | 99.95 / 99.99 / 100.05 | 0.13 / 0.14 / 0.15 | tick met; period* |
| 300 burning + terrain fire (added) | ≤ 50 ms | 3310 (7 ticks) | 11.71 | 11.80 | 11.74 | 99.98 / 100.15 / 100.03 | 0.55 / 0.55 / 0.55 | tick met; period* |
| rain + terrain fire (added) | ≤ 50 ms | 10989 (2 ticks) | 17.08 | 16.96 | 17.26 | 100.10 / 100.03 / 99.23 | 0.22 / 0.28 / 0.22 | tick met; period* |

`*` `met_period` requires median period in `[100.0, 110.0]` ms. Because the chemistry thread waits to an exact
100.0 ms deadline (`wait_until`), sub-millisecond OS wakeup and frame-poll jitter put `period_p50_ms` at
`99.23–99.99` ms on 2–3 rows per run (`met_period = false`), and `100.00–100.26` ms on the remaining 4–5 rows
per run (`met_period = true`). Mean cadence stays 10 Hz across all runs; only the strict `100.0` floor with no
jitter band fails.

Terrain-only chemistry (`terrain fire only`: `1.04–1.05 ms` p95, `0.985–0.993 ms` p50 vs `1.05 ms` / `1.04 ms` in
`T10-17-54`) and the non-fragment engine rows in `bench_core.gd` (`generate`, `level load`, `endless load`,
`endless fly`, `edits`, `raycast`, `get_density`, `build_mesh`) are within noise of `core_2026-11-29T05-21-41`..`T05-24-07`.

### A tower: 1,000 touching pieces, all burning

The rows above hold pieces 2.4–2.5 m apart, which touch nothing. `pieces 1000 touching all burning moving` is a solid
20×10×20 m tower of flush 2×1×2 m slabs on one moving body, lit at the foot until all of it burns
(`core_2026-11-30T10-57-44`, headless, M1): tick p95 **22.4 ms**, period p50 100.4 ms, target ≤ 50 ms, met. The same run:
300 burning moving 4.0 ms (12.0 before), rain 17.3, at rest 0.09.

With real `BondServer` welds and the bridge's main-thread work, `tests/voxel/bench_tower.gd` in tk_build: tick p95
32–34 ms all burning (168 before this change), 10 carves a second 0.6 ms p50 / 2.5 ms p95 a working frame, all 1,000
burning down 0.9 / 6.9 ms (max 16).

The cost was `contact_pass`: single-threaded, sorting every touching cell pair by world position in each of six passes,
four of them for charge with no charge anywhere, and re-scanning the terrain for every moving piece even in open air.
Now each body gathers its own contacts in parallel into per-cell slots, bodies rather than cells are put in canonical
order, a field with no source anywhere skips its passes, lists are looked up once a tick, and pieces with no solid
terrain round them skip the terrain.

### Where the time went (and what fixed every row)

- **`at rest + terrain fire` (`1.36–1.42 ms` added, `2.41–2.45 ms` total `tick_p95_ms` → `0.049–0.079 ms` added, `1.10–1.12 ms` total):**
  Previously, when `terrain_.active_count() > 0` and all 1,000 pieces were at rest, `SimSet::contact_pass`
  built `BoxGrid::pairs` across all 1,000 packed pieces (`10,476` piece–piece pairs), woke `TickPool` 6 times,
  and scanned `has_active_in(terrain, piece)` `6,000` times across the 6 contact passes. Tracking
  `any_frag_active`, computing terrain's active world AABB once when all fragments rest, and skipping `BoxGrid`
  and `TickPool` unless a fragment overlaps terrain's active box (building `BoxGrid` lazily only if a terrain
  contact wakes a fragment, and exiting `contact_pass` once `eval_list` is empty) brought added p95 under `0.08 ms`.
- **Rain (`9,375 ms` → `39 ms` for 300 pieces, `>8.3 s` → `17.7–18.1 ms` for 1,000):** The old README blamed
  `Sim::copy_voxels` copying chunks around the rain box. Profiling the Godot-free core showed ~85% of the rain
  cost was **each piece's `write_element` scanning the whole rain element** (every coordinate inside the
  `44×12×44 m` box, outside the 2 m piece). Clamping both `copy_voxels` and `write_element` to each piece's
  bounded volume, storing active piece cells in a compact flat grid allocated only while active (~9 KB for a 2 m
  piece, freed at rest instead of 99 KB per `16³` chunk), and stepping pieces across `TickPool` (`min(3, cores/2)`
  helpers) cut 1,000-piece rain below 18.1 ms.
- **Demo scenes (`188 / 773 ms` → `7.55–7.88 / 7.40–7.45 ms`) and 1,000 burning (`608 ms` → `12.0–12.4 ms`):** `sample` on the
  procedural demo scene measured **98.2% of `SimSet::tick`** in `find_pairs` walking every active terrain cell
  against all 300 pieces (`6 × Volume::get` and `Volume::density` per-voxel shared-mutex locks in `surface` and
  `probe_contact`) across 5 passes per tick. Limiting terrain scans to `each_stored_in` over each piece's grown
  box, caching persistent touching-cell lists (`ContactCache`, invalidated by core version, terrain chunk stamp,
  or `> 5 mm` corner drift, with per-tick chunk copies), and evaluating pairs in parallel brought both demo scenes
  under 8 ms and 1,000 burning pieces to ~12 ms.
- **Main-thread frame budget (`≤ 2 ms` added p99):** Computing piece mean state on the chemistry thread per
  snapshot (`Snapshot::Piece`) instead of per frame, batching changed poses under one lock, filling and uploading
  the 3D shader cube together at 2 Hz, and budgeting 2 Hz `CUSTOM0` vertex refreshes to `0.5 ms`/frame brought all
  windowed render rows inside the 2 ms budget (`-1.11 to -0.43 ms` level, `0.76 to 1.93 ms` procedural).
