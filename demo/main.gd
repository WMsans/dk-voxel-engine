extends Node3D
## Demo for the dk_voxel engine: a destructible dual-contoured world.
##   R new world   P switch profile   (movement: player.gd, tools: voxel_tools.gd)
## Command line (after --):  --shot=<png>  render beauty shots and quit
##                           --profile=procedural|level  which terrain generation profile to start with
## Profiles: "procedural" = DemoTerrainGenerator, endless; "level" = LevelTerrainGenerator, the hand-made
## Blender level in demo/levels (Bananza-style: bounded, every part authored).
##
## This script is the demo's game: it owns the profiles, spawning, the gold rule and the demo content
## (ruins, trees). Every other node is a standalone piece wired here or in main.tscn:
##   World (plain VoxelWorld)  Player (FlyWalkController)  Player/Tools (VoxelTools)
##   Debris (VoxelDebris)  Underwater (VoxelUnderwater)  HUD  -- and VoxelUtil / BeautyShot static helpers.

const LEVEL_PATH := "res://demo/levels/mini_level.dkvl"
const GOLD := 5
const BARK := 17
const LEAVES := 18
const WOOD := 19
const ICE := 20
const SCORCHED := 21
const WATER := 22
## The trees of the anime-tree-rendering project (made in its blender/*.blend), voxelized when planted.
const TREES: Array[PackedScene] = [
	preload("res://demo/trees/tree_a.glb"), preload("res://demo/trees/tree_b.glb"), preload("res://demo/trees/tree_c.glb"),
	preload("res://demo/trees/pine_a.glb"), preload("res://demo/trees/pine_b.glb"),
]
const TREE_SCALE := 1.6 # at 0.5 m cells the thinnest branches need it to survive voxelizing
const LEVEL_TREE := Vector3(-7.0, 0, -6.0) # from the level's spawn
const GROVE := Vector3(-14.0, 0, 10.0) # the procedural grove's centre, from the spawn
const GROVE_RADIUS := 11.0 # the five trees sit on a ring this far from the centre
const LEVEL_POND := Vector3(6.0, 0, -12.0) # from the level's spawn
const POND := Vector3(13.0, 0, 15.0) # the procedural pond, from the spawn, on the plateau by the hut

@onready var world: VoxelWorld = $World
@onready var player: FlyWalkController = $Player
@onready var tools: VoxelTools = $Player/Tools
@onready var grab: VoxelGrab = $Player/Grab
@onready var debris: VoxelDebris = $Debris
@onready var hud: CanvasLayer = $HUD

var procedural := DemoTerrainGenerator.new()
var level := LevelTerrainGenerator.new()
var profile := "level"
var gold := 0.0
var spawn_token := 0
var shot_path := ""
var pond := Vector3.ZERO # the pond's centre at its water level


func _ready() -> void:
	for a in OS.get_cmdline_user_args():
		if a.begins_with("--shot="):
			shot_path = a.trim_prefix("--shot=")
		elif a.begins_with("--profile="):
			profile = a.trim_prefix("--profile=")
	level.level_path = LEVEL_PATH
	for e in ($WorldEnvironment as WorldEnvironment).compositor.compositor_effects:
		if e is CelEffect and e.enabled:
			light_for_cel(e)
	(world.material as ShaderMaterial).set_shader_parameter(&"leaf_material", LEAVES) # cel shader's scallop marker
	tools.dug.connect(debris.burst)
	grab.torn.connect(debris.burst)
	tools.dug.connect(func(result: Dictionary, _at: Vector3, _f: float, _r: float) -> void:
		gold += result.get("removed", {}).get(GOLD, 0.0))
	player.fell_out.connect(func() -> void:
		player.position = VoxelUtil.ground(world, spawn_position() if profile == "level" else player.position) + Vector3.UP * 2.0)
	hud.visible = shot_path == ""
	_new_world(7)
	if shot_path == "":
		Input.mouse_mode = Input.MOUSE_MODE_CAPTURED


## The cel look (CelEffect) wants view-independent direct light: Lambert terrain without specular (which also marks
## the leaves for the scallop pass) and no sun highlight. Sky reflections stay unless the effect's `reflections` is
## off. The scene itself lights for PBR, and this runs only while the effect is on.
func light_for_cel(cel: CelEffect) -> void:
	(($World as VoxelWorld).material as ShaderMaterial).shader = preload("res://demo/cel/voxel_terrain_cel.gdshader")
	($Sun as DirectionalLight3D).light_specular = 0.0
	if not cel.reflections:
		($WorldEnvironment as WorldEnvironment).environment.reflected_light_source = Environment.REFLECTION_SOURCE_DISABLED


func _new_world(world_seed: int) -> void:
	grab.clear()
	procedural.seed = world_seed
	if profile == "level":
		world.generator = level
		world.bounds_size = Vector3i((level.get_level_size() / (16.0 * world.cell_size)).ceil()) # bounded, like a Bananza VoxelField
	else:
		world.generator = procedural
		world.bounds_size = Vector3i.ZERO # endless: chunks stream around the player's viewer
	world.reset()
	spawn_token += 1 # a quick second R must not leave the old spawn building ruins
	_set_active(false)
	_spawn(spawn_token)


func spawn_position() -> Vector3:
	return level.get_spawn_point() if profile == "level" else Vector3.ZERO


func _set_active(on: bool) -> void:
	player.active = on
	tools.active = on


## Puts the player on the ground at the spawn, then builds the demo content, once the area is streamed in.
func _spawn(token: int) -> void:
	var at := spawn_position()
	# Move the player (and its viewer) to the spawn point before waiting: the origin is outside every
	# viewer's distance after flying away, so waiting there would time out.
	player.position = at + Vector3.UP * 20.0
	player.velocity = Vector3.ZERO
	await VoxelUtil.wait_ready(world, AABB(at + Vector3(-32, 0, -32), Vector3(64, 64, 64)), false) # ground and ruins
	if token != spawn_token:
		return
	var bomb := tools.bomb_scene.instantiate()
	await VoxelUtil.prewarm(player.cam, debris.warm_pairs() + [[(bomb.get_node("Mesh") as MeshInstance3D).mesh, null]])
	bomb.free()
	if token != spawn_token:
		return
	player.position = VoxelUtil.ground(world, at) + Vector3.UP * 3.0
	player.velocity = Vector3.ZERO
	_build_pond(at + (LEVEL_POND if profile == "level" else POND))
	if profile == "procedural":
		_build_ruins(at + Vector3(14.0, 0, -6.0))
		_build_hut(at + Vector3(23.0, 0, 2.0))
		for i in 5: # a grove, one of each tree
			var a := TAU * i / 5
			_plant_tree(TREES[i], at + GROVE + Vector3(cos(a), 0, sin(a)) * GROVE_RADIUS, a * 2.3)
	elif profile == "level":
		_plant_tree(TREES[0], at + LEVEL_TREE)
	await VoxelUtil.wait_ready(world, AABB(player.position + Vector3(-8, -2, -8), Vector3(16, 12, 16)), true) # under the player
	if token != spawn_token:
		return
	_set_active(true)


func _plant_tree(scene: PackedScene, at: Vector3, angle := 0.0) -> void:
	var xf := Transform3D(Basis(Vector3.UP, angle).scaled(Vector3.ONE * TREE_SCALE), VoxelUtil.ground(world, at) + Vector3.DOWN * 0.5)
	VoxelUtil.plant_tree(world, scene, xf, BARK, LEAVES)


## Sharp-edged structures: the Hermite path of the mesher. Everything here is plain CSG on the voxel field.
func _build_ruins(at: Vector3) -> void:
	world.expose_inner_material = false # authored cuts: clean brick, not rubble
	var base := Transform3D(Basis(Vector3.UP, 0.4), VoxelUtil.ground(world, at) + Vector3.UP * 3.0)
	world.build_box(base, Vector3(5, 4.5, 5), 7)
	world.dig_box(base.translated_local(Vector3(0, 0.5, 0)), Vector3(4, 4.0, 4), 9)
	world.dig_box(base.translated_local(Vector3(0, -1.0, 5)), Vector3(1.2, 2.2, 1.5), 9) # door
	world.dig_cylinder(base.translated_local(Vector3(5, 1.0, 0)) * Transform3D(Basis(Vector3.FORWARD, PI * 0.5), Vector3.ZERO), 1.4, 1.5, 9) # round window
	for i in 5: # colonnade
		var p := VoxelUtil.ground(world, at + Vector3(-10.0 - i * 4.0, 0, 9.0))
		world.build_cylinder(Transform3D(Basis(), p + Vector3.UP * 3.0), 0.8, 4.0, 3)
		world.build_box(Transform3D(Basis(), p + Vector3.UP * 7.3), Vector3(1.3, 0.35, 1.3), 3)
	for i in 8: # stairs up to the tower
		world.build_box(base.translated_local(Vector3(0, -4.2 + i * 0.5, 13.0 - i * 1.0)), Vector3(1.6, 0.25, 0.5), 3)
	world.expose_inner_material = true


## A pond: a bowl 17 m across dug into the ground and filled to 1 m below the ground at its centre, shallow at the
## rim and 7 m deep in the middle, and a 3 m block of standing water on its far bank to show side faces.
func _build_pond(at: Vector3) -> void:
	var g := VoxelUtil.ground(world, at)
	world.expose_inner_material = false # the bed shows the ground's own materials, not a dug pit
	world.dig_sphere(g + Vector3.UP * 11.0, 14.0, 9) # a broad bowl 3 m deep, meeting the ground 8.7 m out
	world.dig_sphere(g + Vector3.DOWN * 4.0, 4.0, 9) # and a hole in its middle, 8 m deep
	pond = g + Vector3.DOWN * 1.0
	# Water only fills air: where the ground falls away below the water level around the rim (the procedural
	# plateau's edge), it would stand in the air above the slope. A berm of the ground's own material raises the
	# rim there first, so the water ends against ground everywhere.
	for i in 48:
		var a := TAU * i / 48
		var hit := world.raycast(Vector3(g.x, VoxelUtil.GROUND_FROM, g.z) + Vector3(cos(a), 0, sin(a)) * 8.0, Vector3.DOWN, VoxelUtil.GROUND_FROM + 200.0)
		if hit.has("position") and hit.position.y < pond.y + 0.3:
			world.build_sphere(Vector3(hit.position.x, pond.y - 1.2, hit.position.z), 1.6, hit.material)
	# This fills exactly the bowl below the water level (7.2 m out there).
	world.build_cylinder(Transform3D(Basis(), pond + Vector3.DOWN * 3.6), 7.6, 3.6, WATER)
	var block := VoxelUtil.ground(world, at + Vector3(9.5, 0, -6.0))
	world.build_box(Transform3D(Basis(Vector3.UP, 0.5), block + Vector3.UP * 1.4), Vector3(1.5, 1.5, 1.5), WATER)
	world.expose_inner_material = true


## --shot's lake: a flat sheet of water 120 m across, 2.5 m deep, dug flat out of the hills at `at`, to show that no
## wave tile repeats at lake scale. Returns its view, 25 m over the near shore looking across.
func _build_lake(at: Vector3) -> Array:
	player.global_position = at + Vector3.UP * 40.0 - player.cam.position
	await VoxelUtil.wait_ready(world, AABB(at + Vector3(-64, -40, -64), Vector3(128, 120, 128)), false)
	var g := VoxelUtil.ground(world, at)
	world.expose_inner_material = false
	world.dig_box(Transform3D(Basis(), g + Vector3.UP * 29.0), Vector3(60, 32.0, 60), 9)
	world.build_box(Transform3D(Basis(), g + Vector3.DOWN * 1.75), Vector3(60, 1.25, 60), WATER)
	world.expose_inner_material = true
	return [g + Vector3(0, 25.0, 55.0), g + Vector3(0, 0, -15.0)]


## A 4 x 3 x 4 m wooden hut next to the ruins: walls, roof, doorway, a scorched fire pit and an ice puddle.
func _build_hut(at: Vector3) -> void:
	world.expose_inner_material = false
	var base := Transform3D(Basis(Vector3.UP, -0.3), VoxelUtil.ground(world, at) + Vector3.UP * 1.5)
	world.build_box(base, Vector3(2.0, 1.5, 2.0), WOOD)
	world.dig_box(base, Vector3(1.7, 1.35, 1.7), 0) # walls 0.3 m, floor and roof 0.15 m
	world.dig_box(base.translated_local(Vector3(0, -0.5, 2.0)), Vector3(0.6, 1.0, 0.5), 0) # doorway, 1.2 x 2 m
	world.dig_box(base.translated_local(Vector3(1.0, -1.3, -1.0)), Vector3(0.5, 0.25, 0.5), 0) # fire pit in the floor
	world.build_box(base.translated_local(Vector3(1.0, -1.45, -1.0)), Vector3(0.45, 0.15, 0.45), SCORCHED)
	var puddle := VoxelUtil.ground(world, at + Vector3(5.0, 0, 4.0))
	world.build_box(Transform3D(Basis(Vector3.UP, 0.3), puddle + Vector3.UP * 0.1), Vector3(1.5, 0.25, 1.0), ICE)
	world.expose_inner_material = true


func _unhandled_input(e: InputEvent) -> void:
	if e is InputEventKey and e.pressed and not e.echo:
		match e.keycode:
			KEY_R: _new_world(randi())
			KEY_P:
				profile = "level" if profile == "procedural" else "procedural"
				_new_world(procedural.seed)


func _process(_dt: float) -> void:
	if hud.visible:
		var mat: VoxelMaterialDef = world.material_set.materials[tools.build_mat]
		var controls := "HOLDING: LMB throw  RMB fuse into surface  G drop" if grab.is_holding() else "LMB dig  RMB build  G tear off  Q smooth  E block  F bomb  wheel size  1-6 material  - water  7 fire  8 frost  9 splash  0 lightning"
		hud.info = "brush %.1f m   build: %s   gold: %.1f m³%s\n%s  V fly  R new world  P profile: %s" % [
			tools.brush, mat.name, gold, "   [FLY]" if player.fly else "", controls, profile]
	if shot_path != "" and player.active and world.get_stats().pending == 0 and Engine.get_process_frames() > 60:
		_beauty_shot()


## --shot: stage the views of the current profile (for "procedural", cut a blast crater first), save, quit.
func _beauty_shot() -> void:
	set_process(false)
	player.fly = true
	var views: Array
	if profile == "level":
		var c: Vector3 = level.get_level_size() * 0.5
		var spawn := level.get_spawn_point()
		views = [[c + Vector3(-45, 35, 55), c], [spawn + Vector3(0, 4, 6), c + Vector3(0, 2, 0)],
				[spawn + LEVEL_TREE + Vector3(6, 6, 22), spawn + LEVEL_TREE + Vector3(0, 7, 0)]]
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
	if profile == "procedural":
		views.append(await _build_lake(Vector3(0, 0, -110.0)))
	views += underwater_views()
	await BeautyShot.shoot(world, player.cam, views, shot_path)
	# The pond frozen by a frost element over it (<shot>_frozen_0), then a fire element on the ice melting a hole
	# back to water (<shot>_melted_0). The camera is over the pond, inside the chemistry zone, when each is lit.
	var frozen := [[VoxelUtil.ground(world, pond + _pond_shore()) + Vector3.UP * 2.5, pond]]
	world.add_element_sphere(pond, 8.0, {temperature = -40.0}, 3.0)
	await get_tree().create_timer(4.0).timeout
	await BeautyShot.shoot(world, player.cam, frozen, shot_path.trim_suffix(".png") + "_frozen.png")
	world.add_element_sphere(pond, 3.0, {temperature = 600.0, fire_strength = 1.0}, 3.0)
	await get_tree().create_timer(4.0).timeout
	await BeautyShot.shoot(world, player.cam, frozen, shot_path.trim_suffix(".png") + "_melted.png")
	get_tree().quit()


## The pond's views as [camera, look-at] pairs (--shot and benchmarks/bench_render.gd): from its shore, 1 m over the
## bank, looking low across the water; from 25 m away; grazing, 0.5 m over the water at its edge looking across at
## the far bank; toward the sun, for the glint; the raised water block.
func pond_views() -> Array:
	var shore := _pond_shore()
	var far := Vector3(-4.0, 9.0, -23.0) if profile == "level" else Vector3(18.0, 9.0, 17.0)
	var across := _pond_across()
	var sun := (-($Sun as DirectionalLight3D).global_basis.z * Vector3(1, 0, 1)).normalized()
	var block := VoxelUtil.ground(world, pond + Vector3(9.5, 0, -6.0)) + Vector3.UP * 1.4
	return [[VoxelUtil.ground(world, pond + shore) + Vector3.UP, pond - shore * 0.7 + Vector3.DOWN * 0.2], [pond + far, pond],
			[pond - across * 6.5 + Vector3.UP * 0.5, pond + across * 12.0 + Vector3.UP * 1.0],
			[pond + sun * 9.0 + Vector3.UP * 3.0, pond - sun * 1.0],
			[block + Vector3(-4.5, 2.5, 3.5), block]]


## Under the pond, from over its central hole: across at the bed, straight up at the surface, and up at it at a
## grazing angle, from 1 m down.
func underwater_views() -> Array:
	var across := _pond_across()
	return [[pond + Vector3.DOWN * 1.5, pond + across * 10.0 + Vector3.DOWN * 2.0],
			[pond + Vector3.DOWN * 3.0, pond + Vector3(0, 10.0, 0.05)],
			[pond - across * 3.0 + Vector3.DOWN * 1.0, pond + across * 12.0 + Vector3.UP * 1.5]]


func _pond_shore() -> Vector3:
	return Vector3(-8.5, 0, 5.0) if profile == "level" else Vector3(5.0, 0, 9.0)


func _pond_across() -> Vector3:
	return Vector3(0.5, 0, 0.86) if profile == "level" else Vector3(-0.8, 0, -0.6)
