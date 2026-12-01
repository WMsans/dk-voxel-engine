extends SceneTree
## The cel look's reflections show the scene, not only the sky (CelEffect.reflections, voxel_terrain_cel.gdshader).
## Needs a real renderer:  godot --path . -s tests/cel_reflection_check.gd
## A gold floor with a red brick post on it in the demo level, reflections on against off: the post's mirror image must
## redden the floor below it, through a resize and through freeing and loading the scene again.

const GOLD := 5
const BRICK := 7

var failed := 0


func _initialize() -> void:
	await process_frame
	for run in 2: # the second scene takes over the shader globals the first one's effect let go of
		var main: Node = load("res://demo/main.tscn").instantiate()
		main.profile = "level"
		root.add_child(main)
		while main.player == null or not main.player.active:
			await process_frame
		for n in main.find_children("*", "DynamicResolution", true, false):
			n.set_process(false)
		Input.mouse_mode = Input.MOUSE_MODE_VISIBLE
		main.player.fly = true
		var world: VoxelWorld = main.world
		var g: Vector3 = VoxelUtil.ground(world, main.spawn_position() + main.LEVEL_TREE + Vector3(0, 0, 14)) + Vector3.UP * 0.5
		world.expose_inner_material = false
		world.dig_box(Transform3D(Basis(), g + Vector3.UP * 6.0), Vector3(10, 6, 9), 9)
		world.build_box(Transform3D(Basis(), g + Vector3(0, -0.5, 2)), Vector3(6, 1, 6), GOLD)
		world.build_box(Transform3D(Basis(), g + Vector3(0, 2, -2)), Vector3(2, 2, 0.8), BRICK)
		main.player.global_position = g + Vector3(0, 2.5, 7) - main.player.cam.position
		main.player.cam.look_at(g + Vector3(0, 1, -2))
		await create_timer(1.0).timeout
		while world.get_pending_count() > 0:
			await process_frame
		var cel: CelEffect = main.get_node("WorldEnvironment").compositor.compositor_effects[0]
		var at: Vector3 = g + Vector3(0, 0.5, 0.5) # on the floor between camera and post, where the post is mirrored
		for scale: float in [1.0, 0.75]:
			root.scaling_3d_scale = scale
			cel.reflections = false
			var off := await redness(main.player.cam, at)
			cel.reflections = true
			var on := await redness(main.player.cam, at)
			var ok := on > off + 0.05
			failed += int(not ok)
			print("  %s  load %d, scale %.2f: floor redness %.3f off, %.3f on" % ["ok  " if ok else "FAIL", run, scale, off, on])
		main.free()
		await process_frame
	quit(mini(failed, 1))


## Mean red - blue of the picture around a world point.
func redness(cam: Camera3D, at: Vector3) -> float:
	for f in 10:
		await process_frame
	var img := root.get_texture().get_image()
	var c := Vector2i(cam.unproject_position(at) / Vector2(root.get_visible_rect().size) * Vector2(img.get_size()))
	var sum := 0.0
	for y in range(-8, 8):
		for x in range(-8, 8):
			var p := img.get_pixel(c.x + x, c.y + y)
			sum += p.r - p.b
	return sum / 256.0
