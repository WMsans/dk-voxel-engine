class_name VoxelTools
extends Node
## Dig/build/smooth/block/bomb tools aimed by `camera`. Put it under the body that carries the camera.
##   LMB dig   RMB build   Q smooth   E sharp block   F bomb   wheel brush size   1-6 build material   - water
##   7 fire  8 frost  9 splash  0 lightning, each one chemistry element at the aimed surface.
## Every removal (dig or bomb) is reported through `dug`; connect VoxelDebris.burst or game rules to it.

signal dug(result: Dictionary, at: Vector3, force: float, radius: float)

@export var world: VoxelWorld
@export var camera: Camera3D
@export var bomb_scene: PackedScene ## root must be a VoxelBomb
@export var build_materials: Array[int] = [7, 2, 3, 4, 8, 20, 22] ## keys 1-6 (the last Ice), then - for Water
@export var dig_power := 1
@export var reach := 14.0

var active := true ## main turns tools off until the player has ground under them
var busy := false ## VoxelGrab owns the mouse buttons while it carries a chunk
var brush := 1.6
var build_mat := 7
var cooldown := 0.0

@onready var body := get_parent() as Node3D


func _unhandled_input(e: InputEvent) -> void:
	if not active or Input.mouse_mode != Input.MOUSE_MODE_CAPTURED:
		return
	if e is InputEventMouseButton and e.pressed:
		if e.button_index == MOUSE_BUTTON_WHEEL_UP:
			brush = minf(brush + 0.2, 5.0)
		elif e.button_index == MOUSE_BUTTON_WHEEL_DOWN:
			brush = maxf(brush - 0.2, 0.6)
	elif e is InputEventKey and e.pressed and not e.echo:
		match e.keycode:
			KEY_F: throw_bomb()
			KEY_E: place_block()
			KEY_7: fire()
			KEY_8: frost()
			KEY_9: splash()
			KEY_0: lightning()
			KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_MINUS:
				var i: int = 6 if e.keycode == KEY_MINUS else e.keycode - KEY_1
				if i < build_materials.size():
					build_mat = build_materials[i]


func _physics_process(dt: float) -> void:
	cooldown -= dt
	if not active or busy or cooldown > 0.0 or Input.mouse_mode != Input.MOUSE_MODE_CAPTURED:
		return
	var lmb := Input.is_mouse_button_pressed(MOUSE_BUTTON_LEFT)
	var rmb := Input.is_mouse_button_pressed(MOUSE_BUTTON_RIGHT)
	var smooth := Input.is_physical_key_pressed(KEY_Q)
	if not (lmb or rmb or smooth):
		return
	if lmb:
		dig()
		return
	var hit := _aim()
	if hit.is_empty():
		return
	cooldown = 0.07
	var p: Vector3 = hit.position
	if rmb and p.distance_to(camera.global_position) > brush + 1.2:
		world.build_sphere(p + hit.normal * brush * 0.3, brush, build_mat)
	elif smooth:
		world.smooth_sphere(p, brush * 1.5, 0.6, 1)


## Carves the nearest thing under the crosshair: a loose chunk below `PICK_LAYER` or the terrain. Returns true when
## something was dug.
func dig() -> bool:
	var hit := _surface()
	if hit.is_empty():
		return false
	cooldown = 0.07
	var p: Vector3 = hit.position
	var f: VoxelFragment = hit.get("fragment")
	var result: Dictionary
	if f != null:
		result = f.dig_sphere(p - hit.normal * brush * 0.3, brush, dig_power)
	else:
		result = world.dig_sphere(p - hit.normal * brush * 0.3, brush, dig_power)
	dug.emit(result, p, 4.0, brush)
	return true


## A 1 m sharp-edged cube on the aimed face, snapped to the half-metre grid and to 22.5° of the body's yaw.
func place_block() -> void:
	var hit := _aim()
	if hit.is_empty():
		return
	var p: Vector3 = (hit.position + hit.normal * 0.9).snappedf(0.5)
	if p.distance_to(body.global_position) > 2.2:
		world.build_box(Transform3D(Basis(Vector3.UP, snappedf(body.global_rotation.y, PI / 8.0)), p), Vector3.ONE, build_mat)


## One chemistry element at the aimed surface: the fire arrow, frost, a splash of water, or a lightning strike.
func fire() -> void:
	_element({temperature = 600.0, fire_strength = 1.0}, 0.6, 3.0)

func frost() -> void:
	_element({temperature = -40.0}, 1.5, 3.0)

func splash() -> void:
	_element({wetness = 1.0}, 2.0, 1.0)

func lightning() -> void:
	_element({charge = 1.0}, 1.0, 0.2)


func _element(values: Dictionary, radius: float, life: float) -> void:
	var hit := _aim()
	if not hit.is_empty():
		world.add_element_sphere(hit.position, radius, values, life)


func throw_bomb() -> void:
	var forward := camera.global_basis.z
	var b: VoxelBomb = bomb_scene.instantiate()
	b.world = world
	b.position = camera.global_position - forward
	b.linear_velocity = -forward * 22.0 + Vector3.UP * 3.0
	b.exploded.connect(func(result: Dictionary, at: Vector3, radius: float) -> void: dug.emit(result, at, 13.0, radius))
	world.add_child(b)


## The aimed surface, water included, so water can be dug at its surface and built on. Not from inside water: a
## ray that starts in water stops where it starts.
func _aim() -> Dictionary:
	var from := camera.global_position
	return world.raycast(from, -camera.global_basis.z, reach, not world.is_in_liquid(from))


## The nearer of the terrain surface and a loose chunk. A chunk's hit carries its `fragment` under that key, so a
## dig carves the chunk itself; the terrain's hit has no fragment.
func _surface() -> Dictionary:
	var from := camera.global_position
	var dir := -camera.global_basis.z
	var hit := _aim()
	var pick := body.get_world_3d().direct_space_state.intersect_ray(
			PhysicsRayQueryParameters3D.create(from, from + dir * reach, VoxelGrab.PICK_LAYER))
	if pick.is_empty() or (not hit.is_empty() and from.distance_to(hit.position) <= from.distance_to(pick.position)):
		return hit
	return {position = pick.position, normal = pick.normal, fragment = pick.collider.get_meta(&"fragment", null)}
