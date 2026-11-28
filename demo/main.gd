extends Node3D
## Demo for the dk_voxel engine: a destructible dual-contoured world.
##   R new world   P switch profile   (movement: player.gd, tools: voxel_tools.gd)
## Command line (after --):  --profile=procedural|level  which terrain generation profile to start with
##                           --shot=<png>  render beauty shots and quit (beauty_shot.gd)
## Profiles: "procedural" = DemoTerrainGenerator, endless; "level" = LevelTerrainGenerator, the hand-made
## Blender level in demo/levels (Bananza-style: bounded, every part authored).
##
## This script builds the demo's world: the profiles, spawning and the demo content (ruins, hut, pond, trees).

const LEVEL_PATH := "res://demo/levels/mini_level.dkvl"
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

var procedural := DemoTerrainGenerator.new()
var level := LevelTerrainGenerator.new()
var profile := "level"
var spawn_token := 0
var pond := Vector3.ZERO # the pond's centre at its water level


func _ready() -> void:
	for a in OS.get_cmdline_user_args():
		if a.begins_with("--profile="):
			profile = a.trim_prefix("--profile=")
	level.level_path = LEVEL_PATH
	player.fell_out.connect(func() -> void:
		player.position = VoxelUtil.ground(world, spawn_position() if profile == "level" else player.position) + Vector3.UP * 2.0)
	_new_world(7)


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
