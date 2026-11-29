extends RefCounted
## Shared helpers for the benchmark scripts: timing, percentiles, waiting on the stream, reporting.
## Results print as a table and are written as JSON next to the scripts in benchmarks/results/.

var tree: SceneTree
var name: String
var results := {}
var _order: Array[String] = []


func _init(t: SceneTree, bench_name: String) -> void:
	tree = t
	name = bench_name


static func now_ms() -> float:
	return Time.get_ticks_usec() / 1000.0


static func percentile(samples: PackedFloat64Array, p: float) -> float:
	if samples.is_empty():
		return 0.0
	var s := samples.duplicate()
	s.sort()
	return s[clampi(int(round(p / 100.0 * (s.size() - 1))), 0, s.size() - 1)]


static func mean(samples: PackedFloat64Array) -> float:
	if samples.is_empty():
		return 0.0
	var t := 0.0
	for v in samples:
		t += v
	return t / samples.size()


## Waits until the world has nothing queued for `quiet` frames in a row. Returns elapsed ms, or -1 on timeout.
func await_idle(w: VoxelWorld, timeout_ms := 120000.0, quiet := 3) -> float:
	var t0 := now_ms()
	var q := 0
	while now_ms() - t0 < timeout_ms:
		await tree.process_frame
		if w.get_pending_count() == 0:
			q += 1
			if q >= quiet:
				return now_ms() - t0
		else:
			q = 0
	return -1.0


## Main-thread frame times over `frames` frames: what the engine costs per frame with nothing else changing.
func frame_times(w: VoxelWorld, frames := 180) -> Dictionary:
	await tree.process_frame # whatever the caller just changed does not land in the first frame
	var times := PackedFloat64Array()
	var last := now_ms()
	for i in frames:
		await tree.process_frame
		var t := now_ms()
		times.append(t - last)
		last = t
	return {"frames": frames, "mean": mean(times), "p50": percentile(times, 50), "p99": percentile(times, 99),
			"max": percentile(times, 100), "stats": w.get_stats()}


## Frames until `want` chemistry ticks have completed, or `timeout` seconds pass: the frame times meanwhile, each
## completed tick's own cost, and the wall time between ticks (what the game sees, the wait included). `per_frame`
## runs once before each frame, for a phase that moves something. Set `fail_on_empty` false when a caller marks
## short/empty windows `unmeasured` without aborting the run.
func tick_window(w: VoxelWorld, want: int, timeout: float, per_frame := Callable(), fail_on_empty := true) -> Dictionary:
	var times := PackedFloat64Array()
	var ticks := PackedFloat64Array()
	var periods := PackedFloat64Array()
	var stepped := 0
	var saw_tick := false
	var start := now_ms()
	var last := start
	var last_tick: float = w.get_stats().chem_tick_ms
	var last_at := start
	while now_ms() - start < timeout * 1000.0 and ticks.size() < want:
		if per_frame.is_valid():
			per_frame.call()
		await tree.process_frame
		var t := now_ms()
		times.append(t - last)
		last = t
		var s := w.get_stats()
		if s.chem_tick_ms != last_tick: # a new tick landed
			saw_tick = true
			ticks.append(s.chem_tick_ms)
			periods.append(t - last_at)
			last_tick = s.chem_tick_ms
			last_at = t
		if saw_tick:
			stepped = maxi(stepped, s.fragments_stepped)
	if ticks.is_empty() and fail_on_empty: # no tick ran, so nothing was measured: the row must not pass on percentile's 0.0
		push_error("tick_window: no chemistry tick in %.1f s, nothing measured" % timeout)
		tree.quit(1)
		# shortcut: the bench's closing quit(0) overrides this code, as it does for the carve guard; the callers'
		# "unmeasured" verdict is what keeps the row from passing, so change both together
	return {"frames": times.size(), "mean": mean(times), "p50": percentile(times, 50), "p99": percentile(times, 99),
			"max": percentile(times, 100), "elapsed_ms": now_ms() - start, "ticks": ticks.size(),
			"tick_p50_ms": percentile(ticks, 50), "tick_p95_ms": percentile(ticks, 95),
			"tick_max_ms": percentile(ticks, 100), "period_p50_ms": percentile(periods, 50),
			"period_max_ms": percentile(periods, 100), "stepped": stepped, "stats": w.get_stats()}


## One RigidBody3D carrying `frags` as a compound: a node per fragment at its place in the body, with its mesh
## and its collision, tracked so its chemistry follows the body. Returns the nodes, one per fragment.
static func fragment_rig(w: VoxelWorld, frags: Array, body: RigidBody3D) -> Array[Node3D]:
	var nodes: Array[Node3D] = []
	var volume := 0.0
	for f: VoxelFragment in frags:
		volume += f.get_volume()
		var n := Node3D.new()
		n.position = f.get_center() - body.global_position
		body.add_child(n)
		var mi := MeshInstance3D.new()
		mi.mesh = f.get_mesh()
		n.add_child(mi)
		fragment_shapes(f, n)
		w.track_fragment(f, n)
		nodes.append(n)
	body.mass = maxf(volume * 8.0, 1.0) # the demo's 8 kg per m^3
	return nodes


## Rewrites one fragment node's collision from the fragment: its merged boxes once carved, the mesh's hull before.
static func fragment_shapes(f: VoxelFragment, n: Node3D) -> void:
	for c in n.get_children():
		if c is CollisionShape3D:
			n.remove_child(c)
			c.free()
	var boxes := f.get_collision_boxes()
	if boxes.is_empty():
		var hull: Shape3D = f.get_mesh().create_convex_shape()
		if hull != null:
			var cs := CollisionShape3D.new()
			cs.shape = hull
			n.add_child(cs)
		return
	for b: AABB in boxes:
		var bs := BoxShape3D.new()
		bs.size = b.size
		var cs := CollisionShape3D.new()
		cs.shape = bs
		cs.position = b.get_center()
		n.add_child(cs)


## Carves `pieces` at 10 a second for `secs`, each at a point on its surface through the body's transform, and
## times every carve until the world reports its new mesh and boxes (`fragment_changed`), rewriting that piece's
## collision shape children as the change lands. `nodes` maps each piece to its node in the body.
func carve_window(w: VoxelWorld, pieces: Array[VoxelFragment], nodes: Dictionary, secs := 3.0) -> Dictionary:
	var times := PackedFloat64Array()
	var hole := PackedFloat64Array()
	var issued := {}
	var carved := [0]
	var splits := [0]
	var boxes_min := [1 << 20]
	w.fragment_changed.connect(func(f: VoxelFragment, r: Dictionary) -> void:
		if not issued.has(f):
			return
		fragment_shapes(f, nodes[f])
		hole.append(now_ms() - issued[f])
		boxes_min[0] = mini(boxes_min[0], f.get_collision_boxes().size())
		issued.erase(f)
		if not r.get("chemistry", false):
			carved[0] += 1)
	w.fragment_split.connect(func(_f: VoxelFragment, _ps: Array) -> void: splits[0] += 1)
	var start := now_ms()
	var last := start
	var next := 0.0
	var done := 0
	while now_ms() - start < secs * 1000.0:
		var now := now_ms() - start
		if done < pieces.size() and now >= next:
			next = now + 100.0
			var f: VoxelFragment = pieces[done]
			issued[f] = now_ms()
			f.dig_sphere((nodes[f] as Node3D).global_transform * Vector3(0.9, 0, 0), 0.5, 0)
			done += 1
		await tree.process_frame
		var t := now_ms()
		times.append(t - last)
		last = t
	return {"n": done, "p99": percentile(times, 99), "hole_p50_ms": percentile(hole, 50),
			"hole_p95_ms": percentile(hole, 95), "hole_max_ms": percentile(hole, 100),
			"carved": carved[0], "splits": splits[0], "boxes_min": boxes_min[0]}


## Records one result under `key`. `value` is a Dictionary of metric -> number (or string).
func record(key: String, value: Dictionary) -> void:
	if not results.has(key):
		_order.append(key)
	results[key] = value
	var parts: PackedStringArray = []
	for k in value:
		var v = value[k]
		parts.append("%s=%s" % [k, ("%.3f" % v) if v is float else str(v)])
	print("  %-34s %s" % [key, "  ".join(parts)])


static func system_info() -> Dictionary:
	return {
		"godot": Engine.get_version_info().string,
		"os": OS.get_name() + " " + OS.get_version(),
		"cpu": OS.get_processor_name(),
		"cores": OS.get_processor_count(),
		"gpu": RenderingServer.get_video_adapter_name(),
		"gpu_vendor": RenderingServer.get_video_adapter_vendor(),
		"renderer": RenderingServer.get_current_rendering_method(),
		"display": DisplayServer.get_name(),
		"debug_build": OS.is_debug_build(),
		"date": Time.get_datetime_string_from_system(),
	}


func print_header() -> void:
	print("\n=== %s ===" % name)
	var info := system_info()
	for k in info:
		print("  %-12s %s" % [k, info[k]])
	print("")


## Writes benchmarks/results/<name>_<timestamp>.json and returns its path.
func save() -> String:
	var dir := ProjectSettings.globalize_path("res://benchmarks/results")
	DirAccess.make_dir_recursive_absolute(dir)
	var stamp := Time.get_datetime_string_from_system().replace(":", "-")
	var path := dir.path_join("%s_%s.json" % [name, stamp])
	var ordered := {}
	for k in _order:
		ordered[k] = results[k]
	var f := FileAccess.open(path, FileAccess.WRITE)
	f.store_string(JSON.stringify({"system": system_info(), "results": ordered}, "  ", false))
	f.close()
	print("\nresults written to ", path)
	return path
