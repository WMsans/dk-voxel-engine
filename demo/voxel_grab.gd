class_name VoxelGrab
extends Node
## Tears terrain off into a body you carry, throw, or fuse back. Put it under the body that carries the camera.
##   G tear off / pick up a loose chunk / drop   LMB throw   RMB fuse into the aimed surface
## A hard impact shatters a chunk (reported through tools.dug). A chunk left too far away, or over the
## max_loose cap, fuses into the terrain where it lies: terrain collision only exists near the player.
## A chunk the tools cut in two drops its piece as a new loose chunk at the parent's transform and speed.

signal torn(result: Dictionary, at: Vector3, force: float, radius: float) ## connect VoxelDebris.burst

const PICK_LAYER := 4 ## only loose chunks are on it, so aiming at one ignores everything else
const IMPACT_GRACE := 0.3 ## seconds after letting go in which a velocity jump is the solver, not a hit
const LAND_RAY := 96.0
const PROBES: Array[Vector3] = [Vector3.ZERO, Vector3.UP, Vector3.DOWN, Vector3.LEFT, Vector3.RIGHT, Vector3.FORWARD, Vector3.BACK,
		Vector3(0.577, 0.577, 0.577), Vector3(-0.577, 0.577, 0.577), Vector3(0.577, -0.577, 0.577), Vector3(-0.577, -0.577, 0.577),
		Vector3(0.577, 0.577, -0.577), Vector3(-0.577, 0.577, -0.577), Vector3(0.577, -0.577, -0.577), Vector3(-0.577, -0.577, -0.577)]

@export var world: VoxelWorld
@export var tools: VoxelTools
@export var camera: Camera3D
@export var throw_speed := 26.0
@export var shatter_speed := 13.0 ## velocity lost in one physics step that breaks a chunk
@export var fuse_distance := 36.0 ## inside VoxelWorld.collision_distance
@export var max_loose := 10

var _held: Chunk
var _loose: Array[Chunk] = []

@onready var carrier := get_parent() as CharacterBody3D


class Chunk:
	var body: RigidBody3D
	var mesh: MeshInstance3D
	var fragment: VoxelFragment
	var radius: float
	var velocity: Vector3
	var age := 0.0 ## seconds since it was let go


func _ready() -> void:
	world.fragment_burned_out.connect(_on_burned_out)
	world.fragment_changed.connect(_on_changed)
	world.fragment_split.connect(_on_split)


func is_holding() -> bool:
	return _held != null


## Frees every chunk without touching the terrain: for a world reset.
func clear() -> void:
	if _held:
		_held.body.queue_free()
		_set_held(null)
	for c in _loose:
		c.body.queue_free()
	_loose.clear()


func _unhandled_input(e: InputEvent) -> void:
	if not tools.active or Input.mouse_mode != Input.MOUSE_MODE_CAPTURED:
		return
	if e is InputEventKey and e.pressed and not e.echo and e.keycode == KEY_G:
		if _held:
			_release(carrier.velocity)
		else:
			grab()
	elif _held and e is InputEventMouseButton and e.pressed:
		if e.button_index == MOUSE_BUTTON_LEFT:
			throw()
			get_viewport().set_input_as_handled()
		elif e.button_index == MOUSE_BUTTON_RIGHT:
			fuse()
			get_viewport().set_input_as_handled()


## Picks up the loose chunk under the crosshair, or else tears a new one off the aimed terrain.
func grab() -> bool:
	var from := camera.global_position
	var aim := -camera.global_basis.z
	var pick := carrier.get_world_3d().direct_space_state.intersect_ray(PhysicsRayQueryParameters3D.create(from, from + aim * tools.reach, PICK_LAYER))
	for c in _loose:
		if not pick.is_empty() and c.body == pick.collider:
			_loose.erase(c)
			_hold(c)
			return true
	var hit := world.raycast(from, aim, tools.reach)
	if hit.is_empty():
		return false
	var r := clampf(tools.brush * 1.25, 1.0, 4.0)
	var f: VoxelFragment = world.tear_sphere(hit.position - hit.normal * r * 0.35, r, tools.dig_power)
	if f == null:
		return false
	_hold(_spawn(f))
	torn.emit({removed = {hit.material: 0.8}}, hit.position, 4.0, r * 0.6)
	return true


func throw() -> void:
	if _held:
		_release(-camera.global_basis.z * throw_speed + Vector3.UP * 3.0 + carrier.velocity)


## Builds the held chunk into the aimed surface, half sunk in so it bonds.
func fuse() -> bool:
	if not _held:
		return false
	var hit := world.raycast(camera.global_position, -camera.global_basis.z, tools.reach)
	if hit.is_empty():
		return false
	var at: Vector3 = hit.position + hit.normal * _held.radius * 0.35
	var away := at - carrier.global_position
	if away.length() < _held.radius + 0.7: # slid clear of the player: never entomb them
		at = carrier.global_position + away.normalized() * (_held.radius + 0.7)
	world.untrack_fragment(_held.fragment) # merged: the body is done, so stop following it
	world.merge_fragment(_held.fragment, Transform3D(_held.body.global_basis, at))
	_held.body.queue_free()
	_set_held(null)
	return true


func _physics_process(dt: float) -> void:
	if _held:
		var b := camera.global_basis
		var to := camera.global_position + b.y * (_held.radius + 0.8) - b.z * (_held.radius + 0.5) # overhead, clear of the crosshair
		_held.body.global_position = _held.body.global_position.lerp(to, 1.0 - exp(-14.0 * dt))
	for c in _loose.duplicate():
		c.age += dt
		if c.age > IMPACT_GRACE and (c.velocity - c.body.linear_velocity).length() > shatter_speed:
			_shatter(c)
		elif c.body.global_position.distance_to(carrier.global_position) > fuse_distance or _loose.size() > max_loose and c == _loose[0]:
			_settle(c)
		else:
			c.velocity = c.body.linear_velocity


func _shatter(c: Chunk) -> void:
	_loose.erase(c)
	tools.dug.emit({removed = c.fragment.get_materials()}, c.body.global_position, 13.0, c.radius)
	c.body.queue_free()


## The world reports a tracked chunk that burnt out: it is gone, so free the body that carried it.
func _on_burned_out(f: VoxelFragment) -> void:
	if _held and _held.fragment == f:
		_held.body.queue_free()
		_set_held(null)
	for c in _loose.duplicate():
		if c.fragment == f:
			_loose.erase(c)
			c.body.queue_free()


## A carve landed on a chunk we carry: its mesh and collision follow the new surface (hull, then merged boxes).
func _on_changed(f: VoxelFragment, result: Dictionary) -> void:
	var c := _chunk_of(f)
	if c == null:
		return
	if result.get("empty", false): # dug to nothing: no surface left to carry, settle or draw
		_loose.erase(c)
		if _held == c:
			_set_held(null)
		if is_instance_valid(c.body):
			c.body.queue_free()
		return
	if is_instance_valid(c.body):
		c.mesh.mesh = f.get_mesh() # set_mesh_data swaps in a new ArrayMesh: the drawn mesh must follow it
		f.update_body(c.body)


## A carve cut a chunk in two: each piece becomes its own body where the parent is, carrying its speed on.
func _on_split(parent: VoxelFragment, pieces: Array) -> void:
	var c := _chunk_of(parent)
	if c == null:
		return
	for p: VoxelFragment in pieces:
		_loosen(_spawn_at(p, c.body.transform), c.body.linear_velocity)


func _chunk_of(f: VoxelFragment) -> Chunk:
	if _held and _held.fragment == f:
		return _held
	for c in _loose:
		if c.fragment == f:
			return c
	return null


## Fuses a chunk where it rests. One still in the air fuses where it would land; over the void it is gone.
func _settle(c: Chunk) -> void:
	_loose.erase(c)
	var xf := c.body.global_transform
	var v := c.body.linear_velocity
	if not c.body.sleeping and (v.length() > 0.3 or c.age < 1.0):
		# ponytail: a straight ray, not the ballistic arc; only matters for chunks leaving the collision range
		var hit := world.raycast(xf.origin, v if v.length() > 2.0 else Vector3.DOWN, LAND_RAY)
		if hit.is_empty():
			c.body.queue_free()
			return
		xf.origin = hit.position + hit.normal * c.radius * 0.35
	world.untrack_fragment(c.fragment) # merged: the body is done, so stop following it
	world.merge_fragment(c.fragment, xf)
	c.body.queue_free()


## Terrain does not stop a carried chunk, and let go inside a hill the solver would fling it out.
func _clear_spot(at: Vector3, radius: float) -> Vector3:
	for i in 7: # up first, then back toward the camera
		if _is_clear(at + Vector3.UP * i * 0.5, radius):
			return at + Vector3.UP * i * 0.5
	for i in range(1, 5):
		var p := at.lerp(camera.global_position, i * 0.25)
		if _is_clear(p, radius):
			return p
	return at


func _is_clear(p: Vector3, radius: float) -> bool:
	for d in PROBES:
		if world.get_density(p + d * radius * 0.85) > 0.5:
			return false
	return true


func _spawn(f: VoxelFragment) -> Chunk:
	return _spawn_at(f, Transform3D(Basis(), f.get_center()))


## Builds a body for `f` at `at`. The fragment's mesh is in its own local frame, so the body is what places it.
func _spawn_at(f: VoxelFragment, at: Transform3D) -> Chunk:
	var c := Chunk.new()
	c.fragment = f
	var box := f.get_mesh().get_aabb()
	c.radius = maxf(box.size.x, maxf(box.size.y, box.size.z)) * 0.5
	c.body = RigidBody3D.new()
	c.body.mass = maxf(f.get_volume() * 8.0, 1.0)
	c.body.set_meta(&"fragment", f)
	var mi := MeshInstance3D.new()
	mi.mesh = f.get_mesh()
	mi.material_override = world.get_fragment_material()
	c.body.add_child(mi)
	c.body.transform = at
	world.get_parent().add_child(c.body)
	f.update_body(c.body) # in a space already: the hull while uncarved, its merged boxes after the first dig
	world.track_fragment(f, c.body) # its chemistry follows the body from here on
	c.mesh = mi
	return c


func _hold(c: Chunk) -> void:
	c.body.freeze_mode = RigidBody3D.FREEZE_MODE_KINEMATIC
	c.body.freeze = true
	c.body.collision_layer = 0 # carried through everything: nothing to snag on, and shards can't jam inside it
	c.body.collision_mask = 0
	_set_held(c)


func _release(velocity: Vector3) -> void:
	var c := _held
	_set_held(null)
	c.body.global_position = _clear_spot(c.body.global_position, c.radius)
	_loosen(c, velocity)
	c.body.angular_velocity = Vector3(randf() - 0.5, randf() - 0.5, randf() - 0.5) * 3.0


## Hands a chunk to the physics: solid, pickable, and out of the player's way for a moment.
func _loosen(c: Chunk, velocity: Vector3) -> void:
	c.age = 0.0
	c.body.collision_layer = 1 | PICK_LAYER # layer 1: the player can stand on it
	c.body.collision_mask = 1 | 2
	c.body.add_collision_exception_with(carrier) # let it clear the player first
	get_tree().create_timer(0.4).timeout.connect(func() -> void:
		if is_instance_valid(c.body):
			c.body.remove_collision_exception_with(carrier))
	c.body.freeze = false
	c.body.linear_velocity = velocity
	c.velocity = velocity
	_loose.append(c)


func _set_held(c: Chunk) -> void:
	_held = c
	tools.busy = c != null
	tools.cooldown = 0.35 # the click that let go must not dig
