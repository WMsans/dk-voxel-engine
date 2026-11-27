## The underwater look, while the active camera is in the world's water: the Environment's fog switches to water
## fog (the sky too), and `effect` (tint and wobble) is enabled. On leaving, the air fog is restored exactly as it
## was. The terrain's caustics follow VoxelWorld's `water_camera_in` uniform on their own.
class_name VoxelUnderwater
extends Node

signal underwater_changed(is_underwater: bool)

## Fog fields saved on entering the water and restored on leaving.
const FOG_FIELDS: Array[StringName] = [&"fog_enabled", &"fog_mode", &"fog_light_color", &"fog_density",
		&"fog_sky_affect", &"fog_depth_begin", &"fog_depth_end", &"fog_depth_curve", &"fog_aerial_perspective"]
## Godot's depth fog is pow(smoothstep(0, end, d), curve). With end = FOG_END / fog_density and this curve it is
## within 0.03 of 1 - e^(-(fog_density * d)^2) at every distance.
const FOG_END := 1.927
const FOG_CURVE := 0.79

@export var world: VoxelWorld
## The Environment whose fog is switched; null = the camera's, else the WorldEnvironment's.
@export var environment: Environment
@export var effect: VoxelUnderwaterEffect
## The dark water colour the fog goes to.
@export var fog_color := Color(0.13, 0.20, 0.27)
## k in the fog 1 - e^(-(k d)^2), d in metres: 1/48 is Unbound's (63 % fog at 48 m).
@export var fog_density := 1.0 / 48.0

var is_underwater := false
var _env: Environment # the environment switched to water fog, while underwater
var _saved := {}


func _ready() -> void:
	if effect:
		effect.enabled = false


func _exit_tree() -> void:
	_switch(false) # never leave a shared Environment fogged


func _process(_dt: float) -> void:
	var cam := get_viewport().get_camera_3d()
	_switch(world != null and cam != null and world.is_in_liquid(cam.global_position))


func _switch(on: bool) -> void:
	if on == is_underwater:
		return
	is_underwater = on
	if on:
		var cam := get_viewport().get_camera_3d()
		_env = environment if environment else (cam.environment if cam.environment else get_viewport().find_world_3d().environment)
		if _env:
			for f in FOG_FIELDS:
				_saved[f] = _env.get(f)
			_env.fog_enabled = true
			_env.fog_mode = Environment.FOG_MODE_DEPTH
			_env.fog_light_color = fog_color
			_env.fog_density = 1.0
			_env.fog_sky_affect = 1.0
			_env.fog_depth_begin = 0.0
			_env.fog_depth_end = FOG_END / fog_density
			_env.fog_depth_curve = FOG_CURVE
			_env.fog_aerial_perspective = 0.0
	elif _env:
		for f in _saved:
			_env.set(f, _saved[f])
		_env = null
	if effect:
		effect.enabled = on
	underwater_changed.emit(on)
