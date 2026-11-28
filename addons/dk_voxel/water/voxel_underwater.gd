## The underwater look, while the active camera is in the world's water: the Environment's fog switches to water
## fog (the sky too), and `effect` (tint, wobble and caustics) is enabled and fed the water's level, wave speed and
## wave texture (from `world.water_material`), the fog and the time. On leaving, the air fog is restored exactly as
## it was.
##
## While underwater the world's water material, when it uses voxel_water.gdshader, is switched to
## voxel_water_under.gdshader, the same surface without lighting: from below it has no lit part, and the lit pass
## costs about 1.7 ms at 1080p on an M1. This changes the material resource itself (shared, e.g. a .tres): it is
## switched back on leaving, when the node leaves the tree or is disabled, and when `world.water_material` is replaced
## meanwhile (the new one is switched instead). Parameters live on the material, so they carry over.
class_name VoxelUnderwater
extends Node

signal underwater_changed(is_underwater: bool)

## Fog fields saved on entering the water and restored on leaving.
const FOG_FIELDS: Array[StringName] = [&"fog_enabled", &"fog_mode", &"fog_light_color", &"fog_density",
		&"fog_sky_affect", &"fog_depth_begin", &"fog_depth_end", &"fog_depth_curve", &"fog_aerial_perspective",
		&"fog_light_energy", &"fog_sun_scatter", &"fog_height_density"]
## Godot's depth fog is pow(smoothstep(0, end, d), curve). With end = FOG_END / fog_density and this curve it is
## within 0.03 of 1 - e^(-(fog_density * d)^2) at every distance.
const FOG_END := 1.927
const FOG_CURVE := 0.79
const SHADER := preload("res://addons/dk_voxel/water/voxel_water.gdshader")
const SHADER_UNDER := preload("res://addons/dk_voxel/water/voxel_water_under.gdshader")

@export var world: VoxelWorld
## The Environment whose fog is switched; null = the camera's, else the WorldEnvironment's.
@export var environment: Environment
@export var effect: VoxelUnderwaterEffect
## The dark water colour the fog goes to.
@export var fog_color := Color(0.06, 0.28, 0.36)
## k in the fog 1 - e^(-(k d)^2), d in metres: 1/16 is 63 % fog at 16 m, close to a pond's visibility.
@export var fog_density := 1.0 / 16.0

var is_underwater := false
var _env: Environment # the environment switched to water fog, while underwater
var _saved := {}
var _swapped: ShaderMaterial # the water material switched to SHADER_UNDER, while underwater


func _ready() -> void:
	if effect:
		effect.enabled = false


func _exit_tree() -> void:
	_switch(false) # never leave a shared Environment fogged


func _notification(what: int) -> void:
	if what == NOTIFICATION_DISABLED: # process_mode turned it off: leave the water as if the camera had
		_switch(false)


func _process(_dt: float) -> void:
	var cam := get_viewport().get_camera_3d()
	_switch(world != null and cam != null and world.is_in_liquid(cam.global_position))
	if is_underwater:
		_sync_water(true) # follows a replaced world.water_material
	if is_underwater and effect:
		effect.water_level = world.get_liquid_level(cam.global_position)
		effect.fog_density = fog_density
		effect.time = fmod(Time.get_ticks_usec() * 1e-6, 3600.0) # rolls over like the shaders' TIME
		var wm := world.water_material as ShaderMaterial
		var speed = wm.get_shader_parameter(&"wave_speed") if wm else null
		effect.wave_speed = speed if speed != null else 1.0 # unset: the shader's default
		effect.normal_tex = wm.get_shader_parameter(&"water_normal_tex") if wm else null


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
			_env.fog_light_energy = 1.0
			_env.fog_sun_scatter = 0.0
			_env.fog_height_density = 0.0
	elif _env:
		for f in _saved:
			_env.set(f, _saved[f])
		_env = null
	_sync_water(on)
	if effect:
		effect.enabled = on
	underwater_changed.emit(on)


## Underwater, the world's current water material on the unshaded variant (if it uses SHADER); every material this
## switched earlier, back on SHADER.
func _sync_water(on: bool) -> void:
	var wm := world.water_material as ShaderMaterial if on and world else null
	if wm == _swapped:
		return
	if _swapped and _swapped.shader == SHADER_UNDER:
		_swapped.shader = SHADER
	_swapped = null
	if wm and wm.shader == SHADER:
		wm.shader = SHADER_UNDER
		_swapped = wm
