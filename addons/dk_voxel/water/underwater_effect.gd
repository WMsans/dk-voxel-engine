## The underwater tint, wobble and caustics, after the transparent pass: out = snapshot(uv + 0.00035 * wobble *
## sin((u + v) * 25 + 3 t)) * caustic * tint, where caustic = 1 + (water_caustic(xz) - 0.5) on whatever lies below
## the water level (from the depth buffer), faded by the fog in front of it. After the transparent pass, so after
## any look pass: the demo's cel bands swallow a caustic applied in the terrain shader. VoxelUnderwater enables it
## only while the camera is in water and feeds it the level, wave speed, fog, time and wave texture. Put it in the
## same Compositor as the other effects, after them.
##
## Two dispatches a frame: a snapshot of the colour buffer (VoxelSceneColorEffect's copy shader, scene_color.glsl),
## then underwater.glsl, which reads the snapshot (filtered, the offset is sub-pixel) and this pixel's own depth,
## and writes the colour buffer.
##
## Not a @tool, like CelEffect: one instance serves every viewport it renders.
class_name VoxelUnderwaterEffect
extends CompositorEffect

## Multiplies the image (linear, before tonemapping): water eats the warm end, leaving a deep cyan cast.
@export var tint := Color(0.34 * 0.85, 0.62 * 0.85, 0.74 * 0.85)
## Strength of the screen-uv wobble; 1 = 0.0008 of the screen at most, per octave.
@export var wobble := 2.0

# Set by VoxelUnderwater each frame while underwater.
var water_level := 0.0 # world y of the camera's water
var wave_speed := 1.0 # the water material's
var fog_density := 1.0 / 16.0 # k of the water fog 1 - e^(-(k d)^2)
var time := 0.0 # seconds
var normal_tex: Texture2D # the water's wave normal map; null = no caustics

var _rd: RenderingDevice
var _copy_shader: RID
var _copy_pipeline: RID
var _shader: RID
var _pipeline: RID
var _sampler: RID # linear, clamped: the snapshot
var _nearest: RID # the depth buffer
var _wave_sampler: RID # linear mipmapped, repeating: the wave normal map
var _copy: RID # snapshot of the colour buffer, read while it is written
var _size := Vector2i.ZERO
var _format := -1


func _init() -> void:
	effect_callback_type = EFFECT_CALLBACK_TYPE_POST_TRANSPARENT
	enabled = false
	RenderingServer.call_on_render_thread(_init_rd)


func _init_rd() -> void:
	_rd = RenderingServer.get_rendering_device()
	if not _rd: # headless
		return
	_copy_shader = _rd.shader_create_from_spirv(load("res://addons/dk_voxel/water/scene_color.glsl").get_spirv())
	_copy_pipeline = _rd.compute_pipeline_create(_copy_shader)
	_shader = _rd.shader_create_from_spirv(load("res://addons/dk_voxel/water/underwater.glsl").get_spirv())
	_pipeline = _rd.compute_pipeline_create(_shader)
	var ss := RDSamplerState.new()
	ss.min_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	ss.mag_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	ss.repeat_u = RenderingDevice.SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE
	ss.repeat_v = RenderingDevice.SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE
	_sampler = _rd.sampler_create(ss)
	_nearest = _rd.sampler_create(RDSamplerState.new())
	ss.mip_filter = RenderingDevice.SAMPLER_FILTER_LINEAR
	ss.repeat_u = RenderingDevice.SAMPLER_REPEAT_MODE_REPEAT
	ss.repeat_v = RenderingDevice.SAMPLER_REPEAT_MODE_REPEAT
	_wave_sampler = _rd.sampler_create(ss)


func _notification(what: int) -> void:
	if what != NOTIFICATION_PREDELETE or not _rd:
		return
	for rid in [_copy, _sampler, _nearest, _wave_sampler, _copy_shader, _shader]: # freeing a shader frees its pipeline
		if rid.is_valid():
			_rd.free_rid(rid)


func _render_callback(type: int, render_data: RenderData) -> void:
	if not _rd or type != effect_callback_type:
		return
	var buffers := render_data.get_render_scene_buffers() as RenderSceneBuffersRD
	if not buffers:
		return
	var size := buffers.get_internal_size()
	if size.x == 0 or size.y == 0:
		return
	var color := buffers.get_color_layer(0)
	var format := _rd.texture_get_format(color).format
	if size != _size or format != _format:
		if _copy.is_valid():
			_rd.free_rid(_copy)
		var fmt := RDTextureFormat.new()
		fmt.format = format
		fmt.width = size.x
		fmt.height = size.y
		fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_BIT
		_copy = _rd.texture_create(fmt, RDTextureView.new())
		_size = size
		_format = format
	var groups := Vector3i(ceili(size.x / 8.0), ceili(size.y / 8.0), 1)
	_dispatch(_copy_shader, _copy_pipeline, groups, PackedByteArray(), [_uniform(RenderingDevice.UNIFORM_TYPE_IMAGE, 0, [color]),
			_uniform(RenderingDevice.UNIFORM_TYPE_IMAGE, 1, [_copy])])
	var scene := render_data.get_render_scene_data()
	var cam := scene.get_cam_transform()
	var m := Projection(cam) * scene.get_cam_projection().inverse() # clip (as the image's rows, reverse Z) to world
	var waves := RenderingServer.texture_get_rd_texture(normal_tex.get_rid()) if normal_tex else RID()
	var pc := PackedFloat32Array()
	for c in [m.x, m.y, m.z, m.w]:
		pc.append_array([c.x, c.y, c.z, c.w])
	var bytes := pc.to_byte_array() + PackedInt32Array([size.x, size.y]).to_byte_array()
	bytes += PackedFloat32Array([time, wobble, tint.r, tint.g, tint.b, 1.0, water_level, wave_speed, fog_density,
			1.0 if waves.is_valid() else 0.0, cam.origin.x, cam.origin.y, cam.origin.z, 0.0]).to_byte_array()
	_dispatch(_shader, _pipeline, groups, bytes, [_uniform(RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, [_sampler, _copy]),
			_uniform(RenderingDevice.UNIFORM_TYPE_IMAGE, 1, [color]),
			_uniform(RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 2, [_nearest, buffers.get_depth_layer(0)]),
			_uniform(RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 3, [_wave_sampler, waves if waves.is_valid() else _copy])])


func _dispatch(shader: RID, pipeline: RID, groups: Vector3i, pc: PackedByteArray, uniforms: Array) -> void:
	var list := _rd.compute_list_begin()
	_rd.compute_list_bind_compute_pipeline(list, pipeline)
	_rd.compute_list_bind_uniform_set(list, UniformSetCacheRD.get_cache(shader, 0, uniforms), 0)
	if not pc.is_empty():
		_rd.compute_list_set_push_constant(list, pc, pc.size())
	_rd.compute_list_dispatch(list, groups.x, groups.y, groups.z)
	_rd.compute_list_end()


func _uniform(type: int, binding: int, ids: Array) -> RDUniform:
	var u := RDUniform.new()
	u.uniform_type = type
	u.binding = binding
	for id in ids:
		u.add_id(id)
	return u
