extends SceneTree
## Engine benchmark (CPU side, no rendering needed):
##   godot --headless --path . -s benchmarks/bench_core.gd
## Measures generation + meshing throughput (and how it scales with worker threads), endless-world
## streaming under a moving viewer, level loading, edit cost and re-mesh latency, raycasts, density
## queries, glb voxelizing, and a live-fragments phase (300 tracked pieces: at rest, burning and moving,
## carved, rained on). Prints a table and writes benchmarks/results/core_<time>.json.
## User args (after --):  --quick  fewer repetitions

const Lib := preload("res://benchmarks/bench_lib.gd")
const Util := preload("res://demo/voxel_util.gd")
const LEVEL_PATH := "res://demo/levels/mini_level.dkvl"
const TREES := ["res://demo/trees/tree_a.glb", "res://demo/trees/tree_b.glb", "res://demo/trees/tree_c.glb",
		"res://demo/trees/pine_a.glb", "res://demo/trees/pine_b.glb"]
const BOUNDS := Vector3i(16, 8, 16) # chunks: 128 m x 64 m x 128 m at 0.5 m cells

var lib: Lib
var rng := RandomNumberGenerator.new()
var quick := false


func _initialize() -> void:
	quick = "--quick" in OS.get_cmdline_user_args()
	OS.low_processor_usage_mode_sleep_usec = 0 # headless sleeps 6.9 ms per frame by default, which would floor every frame time
	lib = Lib.new(self, "core")
	lib.print_header()
	rng.seed = 1

	print("-- generation + meshing, bounded %s chunks, procedural --" % BOUNDS)
	var counts := [1, 2, 4, 8, 0] if not quick else [1, 0]
	for n in counts:
		free_world(await bounded_world(n))

	print("\n-- hand-made level (mini_level.dkvl) --")
	await level_load()

	print("\n-- endless world: first load around one viewer --")
	for far in [0, 6]:
		await endless_load(far)

	print("\n-- endless world: moving viewer --")
	for speed in [10.0, 30.0, 100.0]:
		await endless_move(speed, 6.0 if quick else 12.0)

	print("\n-- edits on a settled bounded world --")
	var ew := await bounded_world(0, false)
	await edits(ew)
	await queries(ew)
	await voxelize(ew)
	free_world(ew)

	print("\n-- live fragments: 300 2 m pieces on one compound body --")
	await fragments()

	lib.save()
	quit(0)


## Average main-thread frame time with nothing queued: the engine's per-frame bookkeeping cost.
func idle_frame_ms(frames := 120) -> float:
	await process_frame
	var t0 := Lib.now_ms()
	for i in frames:
		await process_frame
	return (Lib.now_ms() - t0) / frames


func free_world(w: VoxelWorld) -> void:
	if w.has_meta("viewer"):
		(w.get_meta("viewer") as Node).free()
	w.free()


func add_viewer(at: Vector3, dist := 160.0) -> VoxelViewer:
	var v := VoxelViewer.new()
	v.view_distance = dist
	v.position = at
	root.add_child(v)
	return v


## A bounded procedural world, timed from reset() until every chunk is meshed. threads 0 = engine default.
func bounded_world(threads: int, report := true) -> VoxelWorld:
	var w := VoxelWorld.new()
	w.cell_size = 0.5
	w.bounds_size = BOUNDS
	w.threads = threads
	var gen := DemoTerrainGenerator.new()
	gen.seed = 7
	w.generator = gen
	root.add_child(w)
	var size := Vector3(BOUNDS) * 8.0
	var v := add_viewer(size * Vector3(0.5, 1.0, 0.5), size.length())
	var t0 := Lib.now_ms()
	w.reset()
	var idle := await lib.await_idle(w)
	var ms := Lib.now_ms() - t0 if idle >= 0 else -1.0
	var s := w.get_stats()
	if report:
		lib.record("generate threads=%s" % (str(threads) if threads else "default(%d)" % s.threads), {
			"total_ms": ms, "idle_frame_ms": await idle_frame_ms(), "chunks": s.chunks, "meshes": s.meshes, "triangles": s.triangles, "bodies": s.bodies,
			"mesh_ms_per_job": s.mesh_ms, "chunks_per_s": s.chunks / (ms / 1000.0) if ms > 0 else 0.0,
		})
	w.set_meta("viewer", v)
	return w


func level_load() -> void:
	var gen := LevelTerrainGenerator.new()
	gen.level_path = LEVEL_PATH
	var w := VoxelWorld.new()
	w.cell_size = 0.5
	w.generator = gen
	w.bounds_size = Vector3i((gen.get_level_size() / (16.0 * w.cell_size)).ceil())
	root.add_child(w)
	var v := add_viewer(gen.get_level_size() * 0.5, gen.get_level_size().length())
	var t0 := Lib.now_ms()
	w.reset()
	var idle := await lib.await_idle(w)
	var s := w.get_stats()
	lib.record("level load", {"total_ms": Lib.now_ms() - t0 if idle >= 0 else -1.0, "size_m": str(gen.get_level_size()),
			"chunks": s.chunks, "meshes": s.meshes, "triangles": s.triangles, "mesh_ms_per_job": s.mesh_ms})
	w.free()
	v.free()


func endless_world(far: int) -> VoxelWorld:
	var w := VoxelWorld.new()
	w.cell_size = 0.5
	w.far_levels = far
	var gen := DemoTerrainGenerator.new()
	gen.seed = 7
	w.generator = gen
	root.add_child(w)
	return w


func endless_load(far: int) -> void:
	var w := endless_world(far)
	var v := add_viewer(Vector3(0, 40, 0))
	var t0 := Lib.now_ms()
	w.reset()
	var near_ms := -1.0
	var near := AABB(Vector3(-32, -16, -32), Vector3(64, 80, 64))
	while Lib.now_ms() - t0 < 120000.0:
		await process_frame
		if w.is_area_ready(near, false): # meshed at its LOD; collision only exists within collision_distance
			near_ms = Lib.now_ms() - t0
			break
	var idle := await lib.await_idle(w)
	var total := Lib.now_ms() - t0 if idle >= 0 else -1.0
	var s := w.get_stats()
	lib.record("endless load far_levels=%d" % far, {"spawn_ready_ms": near_ms, "total_ms": total,
			"idle_frame_ms": await idle_frame_ms(), "chunks": s.chunks, "far_chunks": s.far_chunks, "meshes": s.meshes, "triangles": s.triangles, "bodies": s.bodies})
	w.free()
	v.free()


## Flies the viewer along +x at `speed` m/s for `secs` of game time in fixed 60 Hz steps (the viewer moves
## speed/60 per frame however long the frame took), so the frame times are the main-thread cost of one game
## frame while streaming, and max_pending shows how far meshing falls behind at that speed.
func endless_move(speed: float, secs: float) -> void:
	var w := endless_world(6)
	var v := add_viewer(Vector3(0, 40, 0))
	w.reset()
	await lib.await_idle(w)
	var frames := PackedFloat64Array()
	var max_pending := 0
	var steps := int(secs * 60.0)
	var t0 := Lib.now_ms()
	var last := t0
	for i in steps:
		v.position.x += speed / 60.0
		await process_frame
		var t := Lib.now_ms()
		frames.append(t - last)
		last = t
		max_pending = maxi(max_pending, w.get_pending_count())
	var behind := AABB(v.position + Vector3(-16, -24, -16), Vector3(32, 64, 32))
	var drain := await lib.await_idle(w)
	var over := 0
	for f in frames:
		if f > 1000.0 / 60.0:
			over += 1
	lib.record("endless fly %d m/s" % int(speed), {"frames": steps, "frame_avg_ms": Lib.mean(frames),
			"frame_p50_ms": Lib.percentile(frames, 50), "frame_p99_ms": Lib.percentile(frames, 99),
			"frame_max_ms": Lib.percentile(frames, 100), "frames_over_16.7ms": over, "max_pending": max_pending,
			"drain_after_ms": drain, "area_ready_at_end": w.is_area_ready(behind, false)})
	w.free()
	v.free()


const WOOD := 7 # the fragments phase's own material set: ids 0-6 are the terrain's, and hold no chemistry


## Wood at id 7: ignites, burns for longer than the measured window, and burns out into nothing.
func frag_materials() -> VoxelMaterialSet:
	var defs: Array[VoxelMaterialDef] = []
	for i in WOOD + 1:
		var d := VoxelMaterialDef.new()
		if i == WOOD:
			d.chem_ignition_temperature = 250.0
			d.chem_burn_duration = 10.0
			d.chem_burn_temperature = 700.0
			d.chem_fire_spread = 1.0
			d.chem_thermal_conductivity = 0.5
		defs.append(d)
	var set := VoxelMaterialSet.new()
	set.materials = defs
	return set


## Live fragments (design: Benchmark and targets). 300 2 m pieces torn from a wooden block and carried by one
## compound body: at rest, 30 burning while the body moves, 10 carves a second, and rain over all 300. Each row
## carries its target and whether it was met; "added" is against the same world with nothing torn from it.
func fragments() -> void:
	var w := VoxelWorld.new()
	w.cell_size = 0.5
	w.bounds_size = Vector3i(8, 4, 8)
	w.material_set = frag_materials()
	var gen := DemoTerrainGenerator.new()
	gen.seed = 7
	w.generator = gen
	root.add_child(w)
	var centre := Vector3(32, 24, 32)
	var viewer := VoxelViewer.new()
	viewer.position = centre
	viewer.view_distance = 56.0
	viewer.chemistry_distance = 40.0 # every piece is inside the zone, so every piece can be stepped
	root.add_child(viewer)
	w.reset()
	await lib.await_idle(w)
	var bare := await lib.frame_times(w, 120)

	# A block to tear the pieces from, taken away again afterwards: the zone then holds the pieces and nothing else.
	var half := Vector3(12, 4, 12)
	w.build_box(Transform3D(Basis(), centre), half, WOOD, true)
	await lib.await_idle(w)
	var spots: Array[Vector3] = []
	for layer in 3:
		for i in 10:
			for k in 10:
				spots.append(centre + Vector3(-10.8 + i * 2.4, layer * 2.5 - 2.5, -10.8 + k * 2.4))
	var frags: Array[VoxelFragment] = []
	for at in spots.slice(0, 300):
		var f := w.tear_sphere(at, 1.0, 0) # 2 m across
		if f != null:
			frags.append(f)
	w.dig_box(Transform3D(Basis(), centre), half, 255, true)
	if frags.size() != 300:
		push_error("fragments: the block gave %d pieces, not 300" % frags.size())
		quit(1)
		return
	var body := RigidBody3D.new()
	body.freeze = true
	body.freeze_mode = RigidBody3D.FREEZE_MODE_KINEMATIC
	body.position = centre
	root.add_child(body)
	var nodes := lib.fragment_rig(w, frags, body)
	await lib.await_idle(w)

	var rest := await lib.tick_window(w, 8, 4.0)
	lib.record("fragments 300 at rest", {"fragments": rest.stats.fragments, "stepped": rest.stepped,
			"frames": rest.frames, "frame_avg_ms": rest.mean, "added_frame_avg_ms": rest.mean - bare.mean,
			"target_added_frame_ms": 0.2, "met_frame": rest.mean - bare.mean <= 0.2,
			"frame_p99_ms": rest.p99, "bare_frame_p99_ms": bare.p99, "ticks": rest.ticks,
			"tick_p50_ms": rest.tick_p50_ms, "tick_p95_ms": rest.tick_p95_ms, "tick_max_ms": rest.tick_max_ms,
			"tick_period_ms": rest.period_p50_ms, "target_tick_ms": 1.0,
			"met_tick": "unmeasured" if rest.ticks == 0 else rest.tick_p95_ms <= 1.0})

	# 30 pieces near the middle lit at once, then the body gliding 2 m/s around a 3 m circle (a body's motion,
	# without the solver): the added frame time while they burn and every piece's transform changes.
	var lit: Array[VoxelFragment] = []
	var far: Array[VoxelFragment] = []
	var node_of := {}
	for i in frags.size():
		node_of[frags[i]] = nodes[i]
		var d := frags[i].get_center().distance_to(centre)
		if d <= 8.0 and lit.size() < 30:
			lit.append(frags[i])
		elif d > 10.0:
			far.append(frags[i])
	if lit.size() != 30 or far.size() < 30:
		push_error("fragments: the block did not give 30 pieces near the middle and 30 away from it")
		quit(1)
		return
	for f in lit:
		w.add_element_sphere(f.get_center(), 1.2, {temperature = 600.0, fire_strength = 1.0}, 6.0)
	var until := Lib.now_ms() + 5000.0
	while Lib.now_ms() < until and _burning(lit) < 30:
		await process_frame
	var from := body.position
	var glide_at := Lib.now_ms()
	var glide := func() -> void:
		var a := (Lib.now_ms() - glide_at) / 1000.0 * 0.67
		body.position = from + Vector3(cos(a), 0.0, sin(a)) * 3.0
	var burn := await lib.tick_window(w, 6, 6.0, glide)
	lib.record("fragments 30 burning, body moving", {"fragments": burn.stats.fragments, "stepped": burn.stepped,
			"burning_at_end": _burning(lit), "frames": burn.frames, "frame_p99_ms": burn.p99,
			"bare_frame_p99_ms": bare.p99, "added_frame_p99_ms": burn.p99 - bare.p99, "target_added_frame_p99_ms": 2.0,
			"met_frame": burn.p99 - bare.p99 <= 2.0, "ticks": burn.ticks, "tick_p50_ms": burn.tick_p50_ms,
			"tick_p95_ms": burn.tick_p95_ms, "tick_max_ms": burn.tick_max_ms, "tick_period_ms": burn.period_p50_ms,
			"target_tick_ms": 50.0,
			"met_tick": "unmeasured" if burn.ticks == 0 else burn.tick_p95_ms <= 50.0})

	# 10 carves a second into pieces the burn never touched, each one until its new mesh and boxes are both ready.
	var carves := await lib.carve_window(w, far.slice(0, 30), node_of)
	if carves.carved != carves.n or carves.hole_p95_ms <= 0.0:
		push_error("fragments: %d carves but %d changes measured" % [carves.n, carves.carved])
		quit(1)
		return
	lib.record("fragments 10 carves a second", {"carves": carves.n, "splits": carves.splits,
			"frame_p99_ms": carves.p99, "bare_frame_p99_ms": bare.p99, "added_frame_p99_ms": carves.p99 - bare.p99,
			"target_added_frame_p99_ms": 2.0, "met_frame": carves.p99 - bare.p99 <= 2.0,
			"hole_p50_ms": carves.hole_p50_ms, "hole_p95_ms": carves.hole_p95_ms, "hole_max_ms": carves.hole_max_ms,
			"carved": carves.carved, "boxes_min": carves.boxes_min, "target_hole_ms": 100.0,
			"met_hole": carves.hole_p95_ms <= 100.0})

	# Rain over all 300: one element box over every piece, so every piece is stepped in every tick. Ticks are slow
	# enough here that the window waits for them rather than counting frames.
	w.add_element_box(Transform3D(Basis(), centre), Vector3(22, 6, 22), {wetness = 1.0}, 6.0)
	var rain := await lib.tick_window(w, 2, 25.0)
	lib.record("fragments rain over all 300", {"fragments": rain.stats.fragments, "stepped": rain.stepped,
			"ticks": rain.ticks, "tick_p50_ms": rain.tick_p50_ms, "tick_p95_ms": rain.tick_p95_ms,
			"tick_max_ms": rain.tick_max_ms, "tick_period_ms": rain.period_p50_ms, "target_tick_ms": 100.0,
			"met_tick": "unmeasured" if rain.ticks == 0 else rain.tick_p95_ms <= 100.0,
			"chem_bytes": rain.stats.chem_bytes, "frame_p99_ms": rain.p99,
			"chem_bytes_note": "the snapshot cube"})
	body.free()
	viewer.free()
	w.free()


func _burning(frags: Array[VoxelFragment]) -> int:
	var n := 0
	for f in frags:
		n += int(f.is_burning())
	return n


## A point on the surface, from a downward raycast at a random x/z inside the world (away from the edges).
func surface_point(w: VoxelWorld) -> Vector3:
	var size := Vector3(BOUNDS) * 8.0
	for i in 32:
		var p := Vector3(rng.randf_range(16, size.x - 16), size.y - 1, rng.randf_range(16, size.z - 16))
		var hit := w.raycast(p, Vector3.DOWN, size.y)
		if not hit.is_empty():
			return hit.position
	return size * 0.5


func edits(w: VoxelWorld) -> void:
	var n := 20 if quick else 60
	var ops := {
		"dig_sphere r=1.6": func(p: Vector3) -> void: w.dig_sphere(p, 1.6, 255),
		"dig_sphere r=4": func(p: Vector3) -> void: w.dig_sphere(p, 4.0, 255),
		"dig_sphere r=8": func(p: Vector3) -> void: w.dig_sphere(p, 8.0, 255),
		"build_sphere r=1.6": func(p: Vector3) -> void: w.build_sphere(p, 1.6, 7),
		"smooth_sphere r=2.4": func(p: Vector3) -> void: w.smooth_sphere(p, 2.4, 0.6, 255),
		"build_box 2x2x2 sharp": func(p: Vector3) -> void: w.build_box(Transform3D(Basis(Vector3.UP, 0.4), p), Vector3(1, 1, 1), 3, true),
		"dig_cylinder r=1.4 sharp": func(p: Vector3) -> void: w.dig_cylinder(Transform3D(Basis(), p), 1.4, 1.5, 255, true),
	}
	for op_name in ops:
		var op: Callable = ops[op_name]
		var call_ms := PackedFloat64Array()
		var lat_ms := PackedFloat64Array()
		for i in n:
			var p := surface_point(w)
			var t0 := Lib.now_ms()
			op.call(p)
			call_ms.append(Lib.now_ms() - t0)
			if i < n / 3: # latency: edit call until its chunks are re-meshed (and collision rebuilt)
				var l := await lib.await_idle(w, 10000.0, 1)
				lat_ms.append(Lib.now_ms() - t0 if l >= 0 else -1.0)
		var batch := await lib.await_idle(w) # the last two thirds were issued back to back
		lib.record(op_name, {"n": n, "call_avg_ms": Lib.mean(call_ms), "call_p95_ms": Lib.percentile(call_ms, 95),
				"remesh_latency_avg_ms": Lib.mean(lat_ms), "remesh_latency_p95_ms": Lib.percentile(lat_ms, 95),
				"batch_drain_ms": batch})


func queries(w: VoxelWorld) -> void:
	var size := Vector3(BOUNDS) * 8.0
	var n := 5000 if quick else 20000
	var origins: Array[Vector3] = []
	var dirs: Array[Vector3] = []
	for i in n:
		origins.append(Vector3(rng.randf_range(0, size.x), rng.randf_range(size.y * 0.5, size.y), rng.randf_range(0, size.z)))
		dirs.append(Vector3(rng.randf_range(-1, 1), rng.randf_range(-1, -0.2), rng.randf_range(-1, 1)).normalized())
	var hits := 0
	var t0 := Lib.now_ms()
	for i in n:
		if not w.raycast(origins[i], dirs[i], 64.0).is_empty():
			hits += 1
	var ms := Lib.now_ms() - t0
	lib.record("raycast 64 m", {"n": n, "us_per_ray": ms * 1000.0 / n, "hit_ratio": float(hits) / n})

	var m := n * 10
	var pts := PackedVector3Array()
	pts.resize(m)
	for i in m:
		pts[i] = Vector3(rng.randf_range(0, size.x), rng.randf_range(0, size.y), rng.randf_range(0, size.z))
	t0 = Lib.now_ms()
	var acc := 0.0
	for i in m:
		acc += w.get_density(pts[i])
	ms = Lib.now_ms() - t0
	lib.record("get_density", {"n": m, "us_per_call": ms * 1000.0 / m})
	await process_frame


func voxelize(w: VoxelWorld) -> void:
	var size := Vector3(BOUNDS) * 8.0
	var per := PackedFloat64Array()
	for i in TREES.size():
		var at := Vector3(24 + i * 18, 0, size.z * 0.5)
		var hit := w.raycast(Vector3(at.x, size.y - 1, at.z), Vector3.DOWN, size.y)
		var xf := Transform3D(Basis().scaled(Vector3.ONE * 1.6), hit.get("position", at + Vector3.UP * 20))
		var scene: PackedScene = load(TREES[i])
		var t0 := Lib.now_ms()
		Util.plant_tree(w, scene, xf, 17, 18)
		per.append(Lib.now_ms() - t0)
	var drain := await lib.await_idle(w)
	lib.record("build_mesh (glb tree)", {"trees": per.size(), "avg_ms": Lib.mean(per), "max_ms": Lib.percentile(per, 100), "remesh_drain_ms": drain})
