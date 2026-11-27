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
  burns, and a fly-mode sprint, with `frames_over_16.7ms`. The demo's `DynamicResolution` stays active, so
  every row records the `render_scale` it ran at. VSync is off. A tiling window manager can override the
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

Fire phase (`render_2026-11-26T17-02-14`):

| | p50 | p99 | render scale |
|---|---|---|---|
| level play fire | 12.3 | 14.3 | 0.95 |
| procedural play fire | 12.6 | 26.6 | 0.7 |

The grove fire covers the five trees and the grass at their feet in the procedural profile, and the planted
tree in the level profile. The player moves around a 6 m ring inside the grove at the 7 m/s walk speed, facing
along it, so the trees stay 5–17 m away and inside the 20 m `chemistry_distance` zone for the whole 10 s. The
fire is alight from ignition through the measured frames and its burn-outs (wood removed, grass → scorched
soil) land inside them; the row records that rather than asserting it, with the ring it actually traced
(`orbit_min_m` / `orbit_max_m`: 5.73–6.14 m here) and the burning points left at the end (`burning_at_end`: 0
here; the fire spread and burned out inside the 10 s). The script fails if the ring leaves 6 ± 0.5 m: the
glide pins the body to the ring, so the only expected drift is the body's collision response (0.14 m in the
recorded run), and that band still catches a walk that drifts off it (the old tangent sign swept 5.12–8.83 m,
which a 3 m band accepted). The walk before this one went straight out, left the chemistry zone about 7 s in,
so its last third had no chemistry in it (it read 20.8).

The ring is glided along the ground, not walked with physics: it crosses a 10 m step (the terrain around the
grove is 10–30 m), where a walking body falls off, is blocked, and drifts 8.8–10 m out against the tree ring.
The initial facing is `UP × radial` in `light_grove()`; the opposite cross product curves the walk *away*
from the centre (a 6 m circle centred 12 m out, i.e. a 6–18 m sweep through the 11 m tree ring).

The target is not met: **26.6 ms p99 with the grove burning, against 16.7**. Every procedural row on this
run carries the same tail (walk+dig 25.8, fly 26.2, orbit p99 25.8) with p50 at 12.6–14.1, so the machine is
still adding stalls (a 1080p animated wallpaper and WindowServer, ~35 % of a core); the bounded level
profile is 14.3. A back-to-back probe of only the fire phase reads 22 ms p99 with chemistry and 17–18 ms with
`chemistry_enabled = false` (p50 13–14 both), so the fire adds about 4–5 ms.

The 0.25 s transition batch is now applied a bounded 128 changes per frame (it used to be one `apply_cells`
of up to 1573 changes, 4.3 ms), with the remainder carried to the next frame, one chunk version bump and one
`terrain_edited` per batch. Pre/post probe p99 is 20.4–20.6 vs 20.3–20.5: the cap removes the single batch
frame (the suite asserts no frame applies more than 128) but does not move p99, because the tail is the
batch's remesh and collision rebuild, which still land once per batch, plus the ~0.7 ms cube upload. **The
anti-goal is therefore unmet by chemistry**: a follow-up task needs to budget that residual (a chemistry
batch's remesh/collision, or the upload), not the apply. The earlier `ImageTexture3D.update()` instead of
`create()` took an upload from 1.2 to 0.7 ms and, on the previous straight walk, the procedural fire p99 from
24.6 to 20.8.
