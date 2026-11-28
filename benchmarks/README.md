# Benchmarks

```
godot --headless --path . -s benchmarks/bench_core.gd            # engine: generation, streaming, edits, queries
godot --headless --path . -s benchmarks/bench_core.gd -- --quick # fewer repetitions
godot --path . -s benchmarks/bench_render.gd                     # the demo scene, windowed: fps, GPU ms
godot --path . -s benchmarks/bench_render.gd -- --profile=level --frames=150 --resolution=1280x720
```

Each run prints a table and writes `benchmarks/results/<core|render>_<time>.json` with the machine info.

- `bench_lib.gd`: shared timing, percentile and result/JSON helpers.
- `bench_core.gd`: a bounded procedural world meshed with 1/2/4/8/default worker threads, the mini level,
  an endless world's first load (with and without far levels), a viewer flying at 10/30/100 m/s in fixed
  60 Hz steps, and on a settled world: edit call cost and edit-to-remesh latency per tool, raycasts,
  `get_density` and glb tree voxelizing. It sets `OS.low_processor_usage_mode_sleep_usec = 0`, because
  headless Godot otherwise sleeps 6.9 ms every frame.
- `bench_render.gd`: `demo/main.tscn` per profile, three fixed views under `full` (as shipped), `no_post`
  (no `CelEffect` pass) and `minimal` (also no SSAO, SSIL, glow, shadows, each only where the scene has
  it), then an orbit with streaming, then `play`: walking while digging at the tools' rate and bombing
  every 1.5 s, lighting the grove with the fire tool's element and circling a 6 m ring inside it while it
  burns, and a fly-mode sprint, with `frames_over_16.7ms`. Between the views and the orbit it measures the demo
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

