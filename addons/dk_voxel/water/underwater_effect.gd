## The underwater tint and wobble, after the transparent pass: out = snapshot(uv + 0.00035 * wobble *
## sin((u + v) * 25 + 3 t)) * tint. VoxelUnderwater enables it only while the camera is in water. Put it in the
## same Compositor as the other effects, after them.
##
## Two dispatches a frame: a snapshot of the colour buffer (VoxelSceneColorEffect's copy shader, scene_color.glsl),
## then underwater.glsl, which reads the snapshot (filtered, the offset is sub-pixel) and writes the colour buffer.
##
## Not a @tool, like CelEffect: one instance serves every viewport it renders.
class_name VoxelUnderwaterEffect
extends CompositorEffect

## Multiplies the image (linear, before tonemapping).
@export var tint := Color(0.80 * 0.85, 0.87 * 0.85, 0.97 * 0.85)
## Strength of the screen-uv wobble; 1 = 0.00035 of the screen at most.
@export var wobble := 2.0

var _rd: RenderingDevice
var _copy_shader: RID
var _copy_pipeline: RID
var _shader: RID
var _pipeline: RID
var _sampler: RID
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


func _notification(what: int) -> void:
	if what != NOTIFICATION_PREDELETE or not _rd:
		return
	for rid in [_copy, _sampler, _copy_shader, _shader]: # freeing a shader frees its pipeline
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
	# sin(3t) repeats every 2 pi / 3 s, so t mod 2 pi keeps the float small without a jump.
	var t := fmod(Time.get_ticks_usec() * 1e-6, TAU)
	var pc := PackedInt32Array([size.x, size.y]).to_byte_array()
	pc += PackedFloat32Array([t, wobble, tint.r, tint.g, tint.b, 1.0]).to_byte_array()
	_dispatch(_shader, _pipeline, groups, pc, [_uniform(RenderingDevice.UNIFORM_TYPE_SAMPLER_WITH_TEXTURE, 0, [_sampler, _copy]),
			_uniform(RenderingDevice.UNIFORM_TYPE_IMAGE, 1, [color])])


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
