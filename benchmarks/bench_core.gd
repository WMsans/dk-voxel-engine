extends SceneTree
## Engine benchmark (CPU side, no rendering needed):
##   godot --headless --path . -s benchmarks/bench_core.gd
## Measures generation + meshing throughput (and how it scales with worker threads), endless-world
## streaming under a moving viewer, level loading, edit cost and re-mesh latency, raycasts, density
## queries, glb voxelizing, the 300-piece fragments phase, and the 1,000-piece pieces phase (with four
## viewers and terrain fire). Prints a table and writes benchmarks/results/core_<time>.json.
## User args (after --):  --quick  fewer repetitions  |  --only=pieces  run the 1,000-piece phase alone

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
	var only := ""
	for a in OS.get_cmdline_user_args():
		if a == "--quick":
			quick = true
		elif a.begins_with("--only="):
			only = a.trim_prefix("--only=")
	OS.low_processor_usage_mode_sleep_usec = 0 # headless sleeps 6.9 ms per frame by default, which would floor every frame time
	lib = Lib.new(self, "core")
	lib.print_header()
	rng.seed = 1

	if only != "" and only != "pieces":
		push_error("bench_core: unknown --only=%s" % only)
		quit(1)
		return

	if only == "":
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

	print("\n-- live pieces: 1000 2 m pieces, four viewers, terrain fire --")
	if not await pieces():
		return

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


const PIECES_TICKS := 20
const PIECES_TIMEOUT := 25.0


## Sets up a 128 x 64 x 128 m world with four viewers (chemistry_distance 40) around (64, 48, 64), optional
## 1,000 2 m wood pieces (10 layers of 10x10, 2.5 m apart, torn from a 24x26x24 m block) on one compound
## RigidBody3D, and an optional ~1,400-cell wooden floor patch floating clear underneath at y = 31.
## `touching`: the pieces are flush 2 x 1 x 2 m slabs instead, a solid tower, so every face is a contact.
func _pieces_setup(with_pieces: bool, with_terrain_fire: bool, touching := false) -> Dictionary:
	var w := VoxelWorld.new()
	w.cell_size = 0.5
	w.bounds_size = BOUNDS
	w.material_set = frag_materials()
	var gen := DemoTerrainGenerator.new()
	gen.seed = 7
	w.generator = gen
	root.add_child(w)

	var centre := Vector3(64, 48, 64)
	var viewers: Array[VoxelViewer] = []
	for off in [Vector3(-10, 0, -10), Vector3(10, 0, -10), Vector3(-10, 0, 10), Vector3(10, 0, 10)]:
		var v := VoxelViewer.new()
		v.position = centre + off
		v.view_distance = 96.0
		v.chemistry_distance = 40.0
		root.add_child(v)
		viewers.append(v)

	w.reset()
	await lib.await_idle(w)
	var bare := await lib.frame_times(w, 120)

	var frags: Array[VoxelFragment] = []
	var body: RigidBody3D = null
	if with_pieces:
		var half := Vector3(12, 13, 12) # 24 x 26 x 24 m block
		w.build_box(Transform3D(Basis(), centre), half, WOOD, true)
		await lib.await_idle(w)
		for layer in 10:
			for i in 10:
				for k in 10:
					var at := centre + Vector3(-10.8 + i * 2.4, layer * 2.5 - 11.25, -10.8 + k * 2.4)
					var f: VoxelFragment
					if touching:
						at = centre + Vector3(-9.0 + i * 2.0, -4.5 + layer, -9.0 + k * 2.0)
						f = w.tear_box(Transform3D(Basis(), at), Vector3(1, 0.5, 1), 0)
					else:
						f = w.tear_sphere(at, 1.0, 0) # 2 m across
					if f != null:
						frags.append(f)
		w.dig_box(Transform3D(Basis(), centre), half, 255, true)
		if frags.size() != 1000:
			push_error("pieces: the block gave %d pieces, not 1000" % frags.size())
			quit(1)
			return {}
		body = RigidBody3D.new()
		body.freeze = true
		body.freeze_mode = RigidBody3D.FREEZE_MODE_KINEMATIC
		body.position = centre
		root.add_child(body)
		lib.fragment_rig(w, frags, body)

	var patch_centre := Vector3(64, 31, 64)
	var patch_half := Vector3(9.25, 0.25, 9.5) # ~1,443 wooden cells, clear of terrain (<= 30 m) and pieces (>= 35.75 m)
	var patch_aabb := AABB(patch_centre - Vector3(16, 2, 16), Vector3(32, 4, 32))
	if with_terrain_fire:
		w.dig_box(Transform3D(Basis(), patch_centre), patch_half + Vector3(2, 2, 2), 255, true)
		w.build_box(Transform3D(Basis(), patch_centre), patch_half, WOOD, true)

	await lib.await_idle(w)
	return {"world": w, "viewers": viewers, "body": body, "frags": frags, "bare": bare, "centre": centre,
			"patch_centre": patch_centre, "patch_half": patch_half, "patch_aabb": patch_aabb}


## Lights 300 pieces near `centre` and/or the wooden floor patch, waits until lighting settles, verifies
## the fire elements reached only their targets (300 +/- 10 pieces, 1,400 +/- 10% terrain cells), and removes
## the ignition elements so subsequent body motion cannot brush unlit pieces into stationary fire spheres.
func _pieces_light(ctx: Dictionary, light_pieces: bool, light_terrain: bool) -> bool:
	var w: VoxelWorld = ctx.world
	var frags: Array[VoxelFragment] = ctx.frags
	var centre: Vector3 = ctx.centre
	var patch_aabb: AABB = ctx.patch_aabb
	var eids: Array[int] = []
	var lit: Array[VoxelFragment] = []
	var unlit: Array[VoxelFragment] = []

	if light_pieces:
		var ranked := frags.duplicate()
		ranked.sort_custom(func(a: VoxelFragment, b: VoxelFragment) -> bool:
			return a.get_center().distance_squared_to(centre) < b.get_center().distance_squared_to(centre))
		lit = ranked.slice(0, 300)
		unlit = ranked.slice(300, ranked.size())
		for f in lit:
			eids.append(w.add_element_sphere(f.get_center(), 1.15, {temperature = 600.0, fire_strength = 1.0}, 10.0, 8.0))

	if light_terrain:
		var ph: Vector3 = ctx.patch_half
		eids.append(w.add_element_box(Transform3D(Basis(), ctx.patch_centre), ph + Vector3(0.25, 0.25, 0.25),
				{temperature = 600.0, fire_strength = 1.0}, 10.0, 8.0))

	var until := Lib.now_ms() + 20000.0
	while Lib.now_ms() < until:
		var pieces_ready := (not light_pieces) or _burning(lit) >= 290
		var terrain_ready := (not light_terrain) or w.get_burning_points(patch_aabb, 10000).size() >= 1260
		if pieces_ready and terrain_ready:
			break
		await process_frame
	# Let one more chemistry tick land so every covered cell has had a chance to ignite before verifying bounds.
	await lib.tick_window(w, 1, 10.0, Callable(), false)

	var b_all := _burning(frags)
	var b_unlit := _burning(unlit)
	var t_all := w.get_burning_points(patch_aabb, 10000).size()
	for id in eids:
		w.remove_element(id)

	if light_pieces and (b_all < 290 or b_all > 310 or b_unlit != 0):
		push_error("pieces: expected 300 +/- 10 burning pieces and 0 unlit burning, got %d (unlit %d)" % [b_all, b_unlit])
		quit(1)
		return false
	if not light_pieces and b_all != 0:
		push_error("pieces: expected 0 burning pieces when unlit, got %d" % b_all)
		quit(1)
		return false
	if light_terrain and (t_all < 1260 or t_all > 1540):
		push_error("pieces: expected 1,400 +/- 10%% burning terrain cells, got %d" % t_all)
		quit(1)
		return false
	if not light_terrain and t_all != 0:
		push_error("pieces: expected 0 burning terrain cells without terrain fire, got %d" % t_all)
		quit(1)
		return false
	return true


func _pieces_glide(body: RigidBody3D) -> Callable:
	var from := body.position
	var glide_at := Lib.now_ms()
	return func() -> void:
		var a := (Lib.now_ms() - glide_at) / 1000.0 * 0.67
		body.position = from + Vector3(cos(a), 0.0, sin(a)) * 3.0


func _pieces_record(row_name: String, ctx: Dictionary, win: Dictionary, target_tick: float, terrain_only: Dictionary) -> void:
	var w: VoxelWorld = ctx.world
	var frags: Array[VoxelFragment] = ctx.frags
	var headless := "headless" if DisplayServer.get_name() == "headless" else ""
	var measured: bool = win.ticks >= PIECES_TICKS
	var has_terrain_sub := not terrain_only.is_empty()
	var terrain_ok: bool = (not has_terrain_sub) or int(terrain_only.ticks) >= PIECES_TICKS
	var stepped_n: int = win.stepped if win.ticks > 0 else 0
	var added_p99: float = win.p99 - ctx.bare.p99
	var met_tick: Variant
	if not measured or not terrain_ok:
		met_tick = "unmeasured"
	elif target_tick <= 0.0:
		met_tick = "n/a"
	elif has_terrain_sub:
		met_tick = (win.tick_p95_ms - terrain_only.tick_p95_ms) <= target_tick
	else:
		met_tick = win.tick_p95_ms <= target_tick
	var met_period: Variant = "unmeasured" if not measured else (win.period_p50_ms >= 100.0 and win.period_p50_ms <= 110.0)
	var met_frame: Variant = headless if headless else ("unmeasured" if not measured else added_p99 <= 2.0)

	var row := {
		"fragments": frags.size(),
		"stepped": stepped_n,
		"burning": _burning(frags),
		"terrain_cells": w.get_burning_points(ctx.patch_aabb, 10000).size(),
		"frames": win.frames,
		"frame_p99_ms": win.p99,
		"bare_frame_p99_ms": ctx.bare.p99,
		"added_frame_p99_ms": added_p99,
		"ticks": win.ticks,
		"tick_p50_ms": win.tick_p50_ms,
		"tick_p95_ms": win.tick_p95_ms,
		"tick_max_ms": win.tick_max_ms,
		"tick_period_ms": win.period_p50_ms,
	}
	if has_terrain_sub:
		row["terrain_only_p95_ms"] = terrain_only.tick_p95_ms
		if measured and terrain_ok:
			row["pieces_tick_p95_ms"] = win.tick_p95_ms - terrain_only.tick_p95_ms
	if target_tick > 0.0:
		row["target_tick_ms"] = target_tick
	row["met_tick"] = met_tick
	row["met_period"] = met_period
	row["met_frame"] = met_frame
	lib.record(row_name, row)


func _pieces_free(ctx: Dictionary) -> void:
	if ctx.is_empty():
		return
	var w: VoxelWorld = ctx.world
	for f: VoxelFragment in ctx.frags:
		w.untrack_fragment(f)
	if ctx.body != null:
		(ctx.body as RigidBody3D).free()
	for v: VoxelViewer in ctx.viewers:
		v.free()
	w.free()


## 1,000 tracked pieces across four viewers (chemistry_distance 40), with and without a ~1,400-cell
## burning terrain patch, plus the terrain-only baseline.
func pieces() -> bool:
	var ctx := await _pieces_setup(true, false)
	if ctx.is_empty():
		return false
	var rest := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, Callable(), false)
	_pieces_record("pieces 1000 at rest", ctx, rest, 1.0, {})

	if not await _pieces_light(ctx, true, false):
		_pieces_free(ctx)
		return false
	var burn := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, _pieces_glide(ctx.body), false)
	_pieces_record("pieces 1000 burning moving", ctx, burn, 50.0, {})
	_pieces_free(ctx)

	# A solid wooden tower, every slab flush on its neighbours: lit at the foot, it all burns, and it moves.
	ctx = await _pieces_setup(true, false, true)
	if ctx.is_empty():
		return false
	for f: VoxelFragment in (ctx.frags as Array).slice(0, 300):
		(ctx.world as VoxelWorld).add_element_sphere(f.get_center(), 0.9, {temperature = 900.0, fire_strength = 1.0}, 1.0)
	var lit_by := Lib.now_ms() + 20000.0
	while _burning(ctx.frags) < 990 and Lib.now_ms() < lit_by:
		await process_frame
	var tower := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, _pieces_glide(ctx.body), false)
	_pieces_record("pieces 1000 touching all burning moving", ctx, tower, 50.0, {})
	_pieces_free(ctx)

	ctx = await _pieces_setup(true, false)
	if ctx.is_empty():
		return false
	(ctx.world as VoxelWorld).add_element_box(Transform3D(Basis(), ctx.centre), Vector3(14, 13.5, 14), {wetness = 1.0}, 20.0)
	var rain := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, Callable(), false)
	_pieces_record("pieces 1000 rain", ctx, rain, 50.0, {})
	_pieces_free(ctx)

	ctx = await _pieces_setup(false, true)
	if ctx.is_empty():
		return false
	if not await _pieces_light(ctx, false, true):
		_pieces_free(ctx)
		return false
	var terrain_only := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, Callable(), false)
	_pieces_record("terrain fire only", ctx, terrain_only, 0.0, {})
	_pieces_free(ctx)

	ctx = await _pieces_setup(true, true)
	if ctx.is_empty():
		return false
	if not await _pieces_light(ctx, false, true):
		_pieces_free(ctx)
		return false
	var rest_tf := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, Callable(), false)
	_pieces_record("pieces 1000 at rest + terrain fire", ctx, rest_tf, 1.0, terrain_only)
	_pieces_free(ctx)

	ctx = await _pieces_setup(true, true)
	if ctx.is_empty():
		return false
	if not await _pieces_light(ctx, true, true):
		_pieces_free(ctx)
		return false
	var burn_tf := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, _pieces_glide(ctx.body), false)
	_pieces_record("pieces 1000 burning moving + terrain fire", ctx, burn_tf, 50.0, terrain_only)
	_pieces_free(ctx)

	ctx = await _pieces_setup(true, true)
	if ctx.is_empty():
		return false
	if not await _pieces_light(ctx, false, true):
		_pieces_free(ctx)
		return false
	(ctx.world as VoxelWorld).add_element_box(Transform3D(Basis(), ctx.centre), Vector3(14, 13.5, 14), {wetness = 1.0}, 20.0)
	var rain_tf := await lib.tick_window(ctx.world, PIECES_TICKS, PIECES_TIMEOUT, Callable(), false)
	_pieces_record("pieces 1000 rain + terrain fire", ctx, rain_tf, 50.0, terrain_only)
	_pieces_free(ctx)
	return true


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
