extends SceneTree
## Rendering benchmark: runs the real demo scene (demo/main.tscn) in a window and measures frame times.
##   godot --path . -s benchmarks/bench_render.gd
##   godot --path . -s benchmarks/bench_render.gd -- --profile=level --frames=150 --resolution=1280x720
## For each terrain profile it waits for the demo's spawn, then renders fixed views under three settings:
##   full     the demo as shipped (the CelEffect compositor pass, SSAO, SSIL, glow, shadows)
##   no_post  without the CelEffect pass
##   minimal  no_post, and also without SSAO, SSIL, glow and sun shadows (each only if the scene enables it)
##   dry      full without the water (see set_dry()): the pond is in these views
## then the demo pond (beauty_shot.gd's views): over it from the shore, grazing across it and toward the sun for the glint,
## and under it across the bed, straight up and grazing up at the surface, each "full" and "dry" (the same view with
## no water drawn, no scene copy and no underwater look); every row records its render scale and the lowest it hit,
## then flies an orbit around the spawn (streaming while rendering), then plays: walks while digging and
## bombing, lights the grove and circles a 6 m ring in it while it burns, and sprints in fly mode (see play()).
## VSync is off and max_fps is 0.
## GPU and render-CPU times come from the RenderingServer's viewport measurements.
## Writes benchmarks/results/render_<time>.json.

const Lib := preload("res://benchmarks/bench_lib.gd")
const MAIN := preload("res://demo/main.tscn")
const FIRE_RING := 6.0 # the procedural fire phase's walk radius around the grove: 7 m/s at 7/6 rad/s

const WATER_VIEWS: Array[String] = ["water shore", "water grazing", "water sun", "underwater across", "underwater up",
		"underwater grazing"]

var lib: Lib
var frames_per := 300
var vp_rid: RID


func _initialize() -> void:
	var profiles := ["level", "procedural"]
	var res := Vector2i(1920, 1080)
	for a in OS.get_cmdline_user_args():
		if a.begins_with("--profile="):
			profiles = [a.trim_prefix("--profile=")]
		elif a.begins_with("--frames="):
			frames_per = int(a.trim_prefix("--frames="))
		elif a.begins_with("--resolution="):
			var wh := a.trim_prefix("--resolution=").split("x")
			res = Vector2i(int(wh[0]), int(wh[1]))
	DisplayServer.window_set_size(res) # a tiling window manager may override this; the size used is reported
	DisplayServer.window_set_vsync_mode(DisplayServer.VSYNC_DISABLED)
	Engine.max_fps = 0
	lib = Lib.new(self, "render")
	lib.print_header()
	vp_rid = root.get_viewport_rid()
	RenderingServer.viewport_set_measure_render_time(vp_rid, true)
	await process_frame
	print("  resolution   %s\n" % DisplayServer.window_get_size())
	for p in profiles:
		await run_profile(p)
	var size := DisplayServer.window_get_size()
	lib.results["resolution"] = {"size": str(size), "megapixels": size.x * size.y / 1e6}
	lib.save()
	quit(0)


func run_profile(profile: String) -> void:
	print("-- profile: %s --" % profile)
	var main := MAIN.instantiate()
	main.profile = profile
	var t0 := Lib.now_ms()
	root.add_child(main)
	while main.player == null: # during _initialize the scene's _ready runs on the first frame
		await process_frame
	var player: Node3D = main.player
	while not player.active and Lib.now_ms() - t0 < 60000.0:
		await process_frame
	lib.record("%s startup" % profile, {"spawn_ms": Lib.now_ms() - t0, "player_active": player.active})
	Input.mouse_mode = Input.MOUSE_MODE_VISIBLE
	player.fly = true
	var world: VoxelWorld = main.world
	var cam: Camera3D = main.player.cam

	for i in views(main, profile).size():
		var view: Array = views(main, profile)[i]
		await place(world, player, cam, view[0], view[1])
		for setting in ["full", "no_post", "minimal"]:
			apply_setting(main, setting)
			await measure("%s view%d %s" % [profile, i, setting], world)
		apply_setting(main, "full")
		set_dry(main, true) # the demo pond is in these views too: as shipped without it, against a build with no water
		await measure("%s view%d dry" % [profile, i], world)
		set_dry(main, false)
	# The pond (demo/beauty_shot.gd's --shot views): shore, grazing and sun glint over it, then the three under it, each
	# as shipped and dry (no water drawn, no scene copy, no underwater look), the same view without water.
	var shots: BeautyShot = main.get_node("BeautyShot")
	var pv: Array = shots.pond_views()
	var water_views: Array = [pv[0], pv[2], pv[3]] + shots.underwater_views()
	for i in water_views.size():
		var view: Array = water_views[i]
		await place(world, player, cam, view[0], view[1])
		# Diving switches shaders and fog: a first-frame hitch can drop DynamicResolution a step, and it holds 2 s
		# before stepping back. Let it recover, so the row is the view's steady state.
		await create_timer(2.5).timeout
		for setting in ["full", "dry"]:
			set_dry(main, setting == "dry")
			await measure("%s %s %s" % [profile, WATER_VIEWS[i], setting], world)
		set_dry(main, false)

	# Orbit: streaming + rendering together, the closest thing to play.
	var centre: Vector3 = main.spawn_position()
	var times := PackedFloat64Array()
	var n := frames_per * 2
	var last := Lib.now_ms()
	for f in n:
		var a := TAU * f / n
		player.global_position = centre + Vector3(cos(a) * 45.0, 28.0, sin(a) * 45.0) - cam.position
		cam.look_at(centre + Vector3.UP * 4.0)
		await process_frame
		var t := Lib.now_ms()
		times.append(t - last)
		last = t
	var s := world.get_stats()
	lib.record("%s orbit" % profile, {"frames": n, "fps_avg": 1000.0 / Lib.mean(times), "frame_p50_ms": Lib.percentile(times, 50),
			"frame_p95_ms": Lib.percentile(times, 95), "frame_p99_ms": Lib.percentile(times, 99), "frame_max_ms": Lib.percentile(times, 100),
			"triangles": s.triangles, "meshes": s.meshes, "render_scale": root.scaling_3d_scale})
	await play(main, profile)
	main.free()
	for i in 5:
		await process_frame


## Play: what a player does, under the full settings. Walks (real input actions, physics body) while digging
## at the tools' own rate and throwing a bomb every 1.5 s, so remeshing, collision rebuilds, debris and bombs
## all land in the measured frames; then lights the grove with the fire tool's element and circles a 6 m ring
## in it while it burns; then sprints in fly mode (streaming at ~28 m/s).
func play(main: Node, profile: String) -> void:
	var player: FlyWalkController = main.player
	var cam: Camera3D = player.cam
	var tools: VoxelTools = main.tools
	var world: VoxelWorld = main.world
	player.fly = false
	player.global_position = VoxelUtil.ground(world, main.spawn_position()) + Vector3.UP * 2.0
	player.velocity = Vector3.ZERO
	cam.rotation = Vector3(-0.45, 0, 0) # looking at the ground a few metres ahead
	await create_timer(0.5).timeout
	await lib.await_idle(world, 30000.0, 10)
	for phase in ["walk+dig", "fire", "fly"]:
		var fly: bool = phase == "fly"
		var fire: bool = phase == "fire"
		if fire:
			await light_grove(main, profile)
		player.fly = fly
		cam.rotation.x = -0.12 if fire else (-0.1 if fly else -0.45)
		var glide: bool = fire and profile == "procedural"
		if not glide:
			Input.action_press(&"ui_up")
		var times := PackedFloat64Array()
		var ring: Vector3 = main.spawn_position() + main.GROVE # the procedural fire walk's ring centre
		var ring_a := atan2(player.global_position.z - ring.z, player.global_position.x - ring.x)
		var orbit_min := 0.0
		var orbit_max := 0.0
		var water_frames := 0 # frames with the demo pond in view
		var t_end := Lib.now_ms() + 10000.0
		var next_dig := 0.0
		var next_bomb := 500.0
		var start := Lib.now_ms()
		var last := start
		while Lib.now_ms() < t_end:
			var now := Lib.now_ms() - start
			if not fire:
				player.rotate_y((0.35 if profile == "level" else 0.08) * (Lib.now_ms() - last) / 1000.0) # level: circle inside the bounds
			elif glide: # 7 m/s on the 6 m ring: stay in the grove's chemistry zone for the whole walk
				# The ring crosses a 10 m terrain step, which a physics walk cannot follow (it falls off and is
				# blocked outside), so the body is glided along the ring on the ground, as the orbit phase does.
				var a: float = ring_a - 7.0 / 6.0 * now / 1000.0 # decreasing angle: the fixed tangent's direction
				player.global_position = VoxelUtil.ground(world, ring + Vector3(cos(a), 0, sin(a)) * FIRE_RING) + Vector3.UP * 2.0
				player.velocity = Vector3.ZERO
				player.rotation.y = atan2(-sin(a), cos(a)) # facing along the ring
			if not fly and not fire and now >= next_dig: # the tools' LMB path, at their 0.07 s cooldown
				next_dig = now + 70.0
				var hit := world.raycast(cam.global_position, -cam.global_basis.z, tools.reach)
				if not hit.is_empty():
					tools.dug.emit(world.dig_sphere(hit.position - hit.normal * tools.brush * 0.3, tools.brush, tools.dig_power), hit.position, 4.0, tools.brush)
			if not fly and not fire and now >= next_bomb:
				next_bomb = now + 1500.0
				tools.throw_bomb()
			await process_frame
			water_frames += int(world.is_water_in_view())
			if glide:
				var d := Vector2(player.global_position.x - ring.x, player.global_position.z - ring.z).length()
				orbit_min = d if orbit_min == 0.0 else minf(orbit_min, d)
				orbit_max = maxf(orbit_max, d)
			var t := Lib.now_ms()
			times.append(t - last)
			last = t
		Input.action_release(&"ui_up")
		var over := 0
		for f in times:
			if f > 1000.0 / 60.0:
				over += 1
		var s := world.get_stats()
		var row := {"frames": times.size(), "fps_avg": 1000.0 / Lib.mean(times),
				"frame_p50_ms": Lib.percentile(times, 50), "frame_p99_ms": Lib.percentile(times, 99),
				"frame_max_ms": Lib.percentile(times, 100), "frames_over_16.7ms": over, "triangles": s.triangles, "bodies": s.bodies,
				"render_scale": root.scaling_3d_scale, "water_in_view_frames": water_frames}
		if glide:
			row["orbit_min_m"] = snappedf(orbit_min, 0.01)
			row["orbit_max_m"] = snappedf(orbit_max, 0.01)
			# The row claims a 6 m ring around the grove for the whole 10 s. The glide sets the position on the
			# ring, so the only expected drift is the body being pushed by collisions (0.14 m in the recorded
			# run); 0.5 m leaves room for that and still fails a walk that drifts off the ring (the old tangent
			# sign swept 5.12-8.83 m, well inside a 3 m band).
			if absf(orbit_max - FIRE_RING) > 0.5 or absf(orbit_min - FIRE_RING) > 0.5:
				push_error("bench_render: the fire walk left its 6 m ring, %.2f-%.2f m from the grove centre" % [orbit_min, orbit_max])
				quit(1)
				return
			# Only the end state is known, so the fire burning out inside the measured frames is recorded, not
			# asserted.
			row["burning_at_end"] = world.get_burning_points(AABB(ring - Vector3(30, 30, 30), Vector3(60, 60, 60))).size()
		lib.record("%s play %s" % [profile, phase], row)


## Puts the player inside the grove, facing along its ring, then lights the procedural profile's five trees
## and the grass at their feet (or the level's planted tree) with the fire tool's element. Play's 10 s glide
## follows at once, so the fire is lit, spreads and burns out inside the measured frames.
func light_grove(main: Node, profile: String) -> void:
	var world: VoxelWorld = main.world
	var player: FlyWalkController = main.player
	await lib.await_idle(world, 30000.0, 10) # the dig phase's remeshes do not belong to this phase's frames
	var spawn: Vector3 = main.spawn_position()
	var centre: Vector3
	var trees: Array[Vector3] = []
	var dir: Vector3
	if profile == "level":
		centre = spawn + main.LEVEL_TREE
		trees.append(centre)
		var from := spawn
		dir = centre - from
		player.global_position = VoxelUtil.ground(world, from) + Vector3.UP * 2.0
	else:
		centre = spawn + main.GROVE
		for i in 5:
			var a := TAU * i / 5
			trees.append(centre + Vector3(cos(a), 0, sin(a)) * main.GROVE_RADIUS)
		# On the ring, the fire phase circles the grove instead of leaving its 20 m chemistry zone: play() glides
		# along the same 6 m ring, toward decreasing angle, i.e. along this tangent (UP x radial).
		var from := centre + (spawn - centre).normalized() * FIRE_RING
		dir = Vector3.UP.cross((from - centre).normalized())
		player.global_position = VoxelUtil.ground(world, from) + Vector3.UP * 2.0
	player.velocity = Vector3.ZERO
	player.rotation = Vector3(0, atan2(-dir.x, -dir.z), 0)
	await create_timer(0.5).timeout
	await lib.await_idle(world, 30000.0, 10) # the grove is meshed before it burns, so its remeshes are the fire's
	for at in trees: # light it last, so the whole burn lands inside the measured frames
		world.add_element_sphere(VoxelUtil.ground(world, at) + Vector3.UP * 0.6, 0.6,
				{temperature = 600.0, fire_strength = 1.0}, 3.0)
	# Guard against a moved grove: if this placement no longer lands in the demo's trees, the phase would
	# measure an empty walk and call it a good frame time.
	var lit := false
	for i in 120:
		await process_frame
		if not world.get_burning_points(AABB(centre - Vector3(30, 30, 30), Vector3(60, 60, 60)), 1).is_empty():
			lit = true
			break
	if not lit:
		push_error("bench_render: the fire phase lit no cell near %s (profile %s)" % [centre, profile])
		quit(1)


## [camera position, look-at] pairs, the demo's own beauty-shot views.
func views(main: Node, profile: String) -> Array:
	if profile == "level":
		var c: Vector3 = main.level.get_level_size() * 0.5
		var spawn: Vector3 = main.level.get_spawn_point()
		return [[c + Vector3(-45, 35, 55), c], [spawn + Vector3(0, 4, 6), c + Vector3(0, 2, 0)],
				[spawn + main.LEVEL_TREE + Vector3(6, 6, 22), spawn + main.LEVEL_TREE + Vector3(0, 7, 0)]]
	var world: VoxelWorld = main.world
	var spawn: Vector3 = main.spawn_position()
	var tower := world.raycast(Vector3(14, 400, -6), Vector3.DOWN, 600.0).get("position", Vector3(14, 20, -6)) as Vector3
	var grove := world.raycast(spawn + main.GROVE + Vector3.UP * 400, Vector3.DOWN, 600.0).get("position", spawn + main.GROVE + Vector3.UP * 20) as Vector3
	return [[tower + Vector3(-20, 14, 30), tower + Vector3(-6, 3, 2)], [grove + Vector3(26, 12, 22), grove + Vector3(0, 8, 0)],
			[Vector3(-70.0, 60.0, 85.0), Vector3(0, 20, 0)]]


## Moves the player body (its VoxelViewer streams the view in) and waits for the stream to settle.
func place(world: VoxelWorld, player: Node3D, cam: Camera3D, at: Vector3, target: Vector3) -> void:
	player.global_position = at - cam.position
	cam.look_at(target)
	await create_timer(0.3).timeout
	await lib.await_idle(world, 30000.0, 10)


## Turns features off for a setting; "full" restores what the scene itself enables (as first seen here).
func apply_setting(main: Node, setting: String) -> void:
	var post := setting == "full"
	var fx := setting != "minimal"
	var we := main.get_node("WorldEnvironment") as WorldEnvironment
	var env := we.environment
	var sun := main.get_node("Sun") as DirectionalLight3D
	if not main.has_meta(&"bench_scene"):
		main.set_meta(&"bench_scene", [env.ssao_enabled, env.ssil_enabled, env.glow_enabled, sun.shadow_enabled])
	var scene: Array = main.get_meta(&"bench_scene")
	for e: CompositorEffect in we.compositor.compositor_effects:
		# The underwater look is VoxelUnderwater's to switch: on only while the camera is in water.
		e.enabled = post and (e is not VoxelUnderwaterEffect or (main.get_node("Underwater") as VoxelUnderwater).is_underwater)
	env.ssao_enabled = fx and scene[0]
	env.ssil_enabled = fx and scene[1]
	env.glow_enabled = fx and scene[2]
	sun.shadow_enabled = fx and scene[3]


## Dry: the same view without water. The water mesh is collapsed off-screen, the scene copy is off and VoxelUnderwater
## is stopped (air fog, no underwater effect). Off restores the water as shipped.
func set_dry(main: Node, dry: bool) -> void:
	var world: VoxelWorld = main.world
	if not main.has_meta(&"bench_water"):
		var none := ShaderMaterial.new()
		none.shader = Shader.new()
		none.shader.code = "shader_type spatial; render_mode unshaded; void vertex() { POSITION = vec4(2.0, 2.0, 2.0, 1.0); } void fragment() {}"
		main.set_meta(&"bench_water", [world.water_material, none])
	world.water_material = main.get_meta(&"bench_water")[1 if dry else 0]
	for e: CompositorEffect in (main.get_node("WorldEnvironment") as WorldEnvironment).compositor.compositor_effects:
		if e is VoxelSceneColorEffect:
			e.enabled = not dry
	# A disabled VoxelUnderwater leaves the water (air fog, no effect, the water shader restored).
	(main.get_node("Underwater") as VoxelUnderwater).process_mode = Node.PROCESS_MODE_DISABLED if dry else Node.PROCESS_MODE_INHERIT


func measure(key: String, world: VoxelWorld) -> void:
	for i in 20: # warm-up: shader compiles and pipeline changes after a setting switch
		await process_frame
	var times := PackedFloat64Array()
	var gpu := PackedFloat64Array()
	var cpu := PackedFloat64Array()
	var scale_min := root.scaling_3d_scale
	var last := Lib.now_ms()
	for f in frames_per:
		await process_frame
		var t := Lib.now_ms()
		times.append(t - last)
		last = t
		scale_min = minf(scale_min, root.scaling_3d_scale)
		gpu.append(RenderingServer.viewport_get_measured_render_time_gpu(vp_rid))
		cpu.append(RenderingServer.viewport_get_measured_render_time_cpu(vp_rid))
	var s := world.get_stats()
	lib.record(key, {"fps_avg": 1000.0 / Lib.mean(times), "frame_p50_ms": Lib.percentile(times, 50),
			"frame_p99_ms": Lib.percentile(times, 99), "gpu_ms": Lib.mean(gpu), "render_cpu_ms": Lib.mean(cpu),
			"triangles": s.triangles, "render_scale": root.scaling_3d_scale, "render_scale_min": scale_min, "draw_calls": RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TOTAL_DRAW_CALLS_IN_FRAME),
			"primitives": RenderingServer.get_rendering_info(RenderingServer.RENDERING_INFO_TOTAL_PRIMITIVES_IN_FRAME)})
