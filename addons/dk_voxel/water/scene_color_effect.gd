## The water's view of the scene behind it: a copy of the colour buffer made before the transparent pass, handed to
## `material` as `scene_color_tex` (a Texture2DRD). Put it in the same Compositor as any pre-transparent look pass
## (the demo's CelEffect), after it in the array: effects at one callback run in array order, so the copy holds
## the finished opaque image and the water refracts that.
##
## Instead of hint_screen_texture: Godot 4.7 copies the screen texture before PRE_TRANSPARENT (it would miss such
## a look pass) and builds a mip chain the water never reads, ~1.4 ms at 1080p on an M1. This is one plain copy,
## by compute (scene_color.glsl): the colour buffer has no copy-from usage.
##
## Not a @tool, like CelEffect: one instance serves every viewport it renders.
class_name VoxelSceneColorEffect
extends CompositorEffect

## The water material that reads `scene_color_tex`.
@export var material: ShaderMaterial:
	set(m):
		material = m
		if material:
			material.set_shader_parameter(&"scene_color_tex", _tex)

var _rd: RenderingDevice
var _shader: RID
var _pipeline: RID
var _tex := Texture2DRD.new()
var _copy: RID
var _size := Vector2i.ZERO
var _format := -1


func _init() -> void:
	effect_callback_type = EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT
	RenderingServer.call_on_render_thread(_init_rd)


func _init_rd() -> void:
	_rd = RenderingServer.get_rendering_device()
	_shader = _rd.shader_create_from_spirv(load("res://addons/dk_voxel/water/scene_color.glsl").get_spirv())
	_pipeline = _rd.compute_pipeline_create(_shader)


func _notification(what: int) -> void:
	if what != NOTIFICATION_PREDELETE or not _rd:
		return
	for rid in [_copy, _shader]: # freeing the shader frees its pipeline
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
		var fmt := RDTextureFormat.new()
		fmt.format = format
		fmt.width = size.x
		fmt.height = size.y
		fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_BIT
		var old := _copy
		_copy = _rd.texture_create(fmt, RDTextureView.new())
		# Swap between frames: replacing the texture mid-frame drops the material's uniform set under the draws
		# already queued. Until then the water reads the old copy (or Texture2DRD's placeholder) for a frame.
		_swap.call_deferred(_copy, old)
		_size = size
		_format = format
	var list := _rd.compute_list_begin()
	_rd.compute_list_bind_compute_pipeline(list, _pipeline)
	_rd.compute_list_bind_uniform_set(list, UniformSetCacheRD.get_cache(_shader, 0, [_image(0, color), _image(1, _copy)]), 0)
	_rd.compute_list_dispatch(list, ceili(size.x / 8.0), ceili(size.y / 8.0), 1)
	_rd.compute_list_end()


## The material's texture now shows `copy`; `old` is freed after it.
func _swap(copy: RID, old: RID) -> void:
	_tex.texture_rd_rid = copy
	RenderingServer.call_on_render_thread(func() -> void:
		if old.is_valid():
			_rd.free_rid(old))


func _image(binding: int, rid: RID) -> RDUniform:
	var u := RDUniform.new()
	u.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	u.binding = binding
	u.add_id(rid)
	return u
