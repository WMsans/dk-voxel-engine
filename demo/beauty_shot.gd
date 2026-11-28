class_name BeautyShot
extends Node
## --shot=<png> (after --): once the demo's world is built, renders its views to <png>_N.png, then the pond frozen
## (<png>_frozen_0) and melted (<png>_melted_0), and quits. Without it this node does nothing.
## shoot() renders any list of [camera position, look-at target] views, printing fps per view.

## main.gd: the profile, the level and the pond it built.
@export var demo: Node
@export var sun: DirectionalLight3D
@export var hud: CanvasLayer

var path := ""


func _ready() -> void:
	for a in OS.get_cmdline_user_args():
		if a.begins_with("--shot="):
			path = a.trim_prefix("--shot=")
	set_process(path != "")
	if path != "":
		hud.visible = false
		Input.mouse_mode = Input.MOUSE_MODE_VISIBLE


func _process(_dt: float) -> void:
	if demo.player.active and demo.world.get_stats().pending == 0 and Engine.get_process_frames() > 60:
		set_process(false)
		_shoot_demo()


static func shoot(world: VoxelWorld, cam: Camera3D, views: Array, path: String) -> void:
	var tree := world.get_tree()
	var mover := cam.get_parent() as Node3D # move the body, so its VoxelViewer streams the view in
	for i in views.size():
		mover.global_position = views[i][0] - cam.position
		cam.look_at(views[i][1])
		await tree.create_timer(0.3).timeout
		var quiet := 0
		while quiet < 3: # let the stream around the new viewpoint settle
			await tree.process_frame
			quiet = quiet + 1 if world.get_pending_count() == 0 else 0
		var t0 := Time.get_ticks_usec()
		for f in 100:
			await tree.process_frame
		print("view %d: %.0f fps" % [i, 100.0e6 / (Time.get_ticks_usec() - t0)])
		world.get_viewport().get_texture().get_image().save_png("%s_%d.png" % [path.trim_suffix(".png"), i])
	print("shots saved ", world.get_stats())


## Stages the views of the current profile (for "procedural", cut a blast crater first), saves, quits.
func _shoot_demo() -> void:
	var world: VoxelWorld = demo.world
	var player: FlyWalkController = demo.player
	player.fly = true
	var views: Array
	if demo.profile == "level":
		var c: Vector3 = demo.level.get_level_size() * 0.5
		var spawn: Vector3 = demo.level.get_spawn_point()
		views = [[c + Vector3(-45, 35, 55), c], [spawn + Vector3(0, 4, 6), c + Vector3(0, 2, 0)],
				[spawn + demo.LEVEL_TREE + Vector3(6, 6, 22), spawn + demo.LEVEL_TREE + Vector3(0, 7, 0)]]
	else:
		var tower := VoxelUtil.ground(world, Vector3(14.0, 0, -6.0))
		world.dig_sphere(tower + Vector3(-9, 0.5, 6), 3.2, 2)
		world.dig_sphere(tower + Vector3(-12, -1.5, 3), 2.6, 2)
		world.build_sphere(tower + Vector3(-5, 1.0, 12), 1.8, 8)
		var crater := VoxelUtil.ground(world, Vector3(-30.0, 0, 20.0))
		for i in 4:
			world.dig_sphere(crater + Vector3(i * 2.5, -1.0 - i * 2.2, 0), 5.0, 2)
		var grove := VoxelUtil.ground(world, Vector3(-14.0, 0, 10.0))
		var hut := VoxelUtil.ground(world, Vector3(23.0, 0, 2.0))
		views = [
			[tower + Vector3(-20, 14, 30), tower + Vector3(-6, 3, 2)],
			[hut + Vector3(-9, 5, 11), hut + Vector3(0, 1.5, 0)],
			[grove + Vector3(26, 12, 22), grove + Vector3(0, 8, 0)],
			[Vector3(-70.0, 60.0, 85.0), Vector3(0, 20, 0)],
			[crater + Vector3(-9, 5, 7), crater + Vector3(4, -5, 0)],
		]
	views += pond_views()
	if demo.profile == "procedural":
		views.append(await _build_lake(Vector3(0, 0, -110.0)))
	views += underwater_views()
	await shoot(world, player.cam, views, path)
	# The pond frozen by a frost element over it, then a fire element on the ice melting a hole back to water. The
	# camera is over the pond, inside the chemistry zone, when each is lit.
	var pond: Vector3 = demo.pond
	var frozen := [[VoxelUtil.ground(world, pond + _pond_shore()) + Vector3.UP * 2.5, pond]]
	world.add_element_sphere(pond, 8.0, {temperature = -40.0}, 3.0)
	await get_tree().create_timer(4.0).timeout
	await shoot(world, player.cam, frozen, path.trim_suffix(".png") + "_frozen.png")
	world.add_element_sphere(pond, 3.0, {temperature = 600.0, fire_strength = 1.0}, 3.0)
	await get_tree().create_timer(4.0).timeout
	await shoot(world, player.cam, frozen, path.trim_suffix(".png") + "_melted.png")
	get_tree().quit()


## The pond's views as [camera, look-at] pairs (also benchmarks/bench_render.gd): from its shore, 1 m over the
## bank, looking low across the water; from 25 m away; grazing, 0.5 m over the water at its edge looking across at
## the far bank; toward the sun, for the glint; the raised water block.
func pond_views() -> Array:
	var pond: Vector3 = demo.pond
	var shore := _pond_shore()
	var far := Vector3(-4.0, 9.0, -23.0) if demo.profile == "level" else Vector3(18.0, 9.0, 17.0)
	var across := _pond_across()
	var to_sun := (-sun.global_basis.z * Vector3(1, 0, 1)).normalized()
	var block := VoxelUtil.ground(demo.world, pond + Vector3(9.5, 0, -6.0)) + Vector3.UP * 1.4
	return [[VoxelUtil.ground(demo.world, pond + shore) + Vector3.UP, pond - shore * 0.7 + Vector3.DOWN * 0.2], [pond + far, pond],
			[pond - across * 6.5 + Vector3.UP * 0.5, pond + across * 12.0 + Vector3.UP * 1.0],
			[pond + to_sun * 9.0 + Vector3.UP * 3.0, pond - to_sun * 1.0],
			[block + Vector3(-4.5, 2.5, 3.5), block]]


## Under the pond, from over its central hole: across at the bed, straight up at the surface, and up at it at a
## grazing angle, from 1 m down.
func underwater_views() -> Array:
	var pond: Vector3 = demo.pond
	var across := _pond_across()
	return [[pond + Vector3.DOWN * 1.5, pond + across * 10.0 + Vector3.DOWN * 2.0],
			[pond + Vector3.DOWN * 3.0, pond + Vector3(0, 10.0, 0.05)],
			[pond - across * 3.0 + Vector3.DOWN * 1.0, pond + across * 12.0 + Vector3.UP * 1.5]]


func _pond_shore() -> Vector3:
	return Vector3(-8.5, 0, 5.0) if demo.profile == "level" else Vector3(5.0, 0, 9.0)


func _pond_across() -> Vector3:
	return Vector3(0.5, 0, 0.86) if demo.profile == "level" else Vector3(-0.8, 0, -0.6)


## The lake: a flat sheet of water 120 m across, 2.5 m deep, dug flat out of the hills at `at`, to show that no
## wave tile repeats at lake scale. Returns its view, 25 m over the near shore looking across.
func _build_lake(at: Vector3) -> Array:
	var world: VoxelWorld = demo.world
	var player: FlyWalkController = demo.player
	player.global_position = at + Vector3.UP * 40.0 - player.cam.position
	await VoxelUtil.wait_ready(world, AABB(at + Vector3(-64, -40, -64), Vector3(128, 120, 128)), false)
	var g := VoxelUtil.ground(world, at)
	world.expose_inner_material = false
	world.dig_box(Transform3D(Basis(), g + Vector3.UP * 29.0), Vector3(60, 32.0, 60), 9)
	world.build_box(Transform3D(Basis(), g + Vector3.DOWN * 1.75), Vector3(60, 1.25, 60), demo.WATER)
	world.expose_inner_material = true
	return [g + Vector3(0, 25.0, 55.0), g + Vector3(0, 0, -15.0)]
