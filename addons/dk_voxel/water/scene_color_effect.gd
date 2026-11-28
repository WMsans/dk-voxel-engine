## The water's view of the scene behind it: a copy of the colour buffer made before the transparent pass, handed to
## `material` as `scene_color_tex` (a Texture2DRD). Put it in the same Compositor as any pre-transparent look pass
## (the demo's CelEffect), after it in the array: effects at one callback run in array order, so the copy holds
## the finished opaque image and the water refracts that.
##
## Instead of hint_screen_texture: Godot 4.7 copies the screen texture before PRE_TRANSPARENT (it would miss such
## a look pass) and builds a mip chain the water never reads, ~1.4 ms at 1080p on an M1. This is one plain copy,
## by compute (scene_color.glsl): the colour buffer has no copy-from usage.
##
## A look pass that already writes the finished opaque image can write the copy too (provide_copy()), which saves this
## effect's own copy, a full read and write of the screen (~0.3 ms at 1080p on an M1).
##
## The copy is skipped on frames with no water in view: VoxelWorld publishes that on the material as meta
## "water_in_view" just before each frame is drawn (no meta = always copy). The effect also keeps the material's
## `scene_color_ready` true only while the copy is live (shown and the effect enabled), so the water falls back to
## plain tinted alpha instead of refracting a placeholder or a frozen image (in the editor, before the first copy,
## with the effect switched off).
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
			_ready_pushed = -1

var _rd: RenderingDevice
var _shader: RID
var _pipeline: RID
var _tex := Texture2DRD.new()
var _copy: RID
var _size := Vector2i.ZERO
var _format := -1
var _pending: Array[RID] = [] # replaced copies, freed once the swap that retires them has run
var _shown := false # the material's texture shows a copy
var _ready_pushed := -1 # scene_color_ready as last set on the material, -1 = not yet
var _provided := false # provide_copy() handed out the copy this frame


func _init() -> void:
	effect_callback_type = EFFECT_CALLBACK_TYPE_PRE_TRANSPARENT
	RenderingServer.call_on_render_thread(_init_rd)
	RenderingServer.frame_pre_draw.connect(_push_ready)


func _init_rd() -> void:
	_rd = RenderingServer.get_rendering_device()
	_shader = _rd.shader_create_from_spirv(load("res://addons/dk_voxel/water/scene_color.glsl").get_spirv())
	_pipeline = _rd.compute_pipeline_create(_shader)


func _notification(what: int) -> void:
	if what != NOTIFICATION_PREDELETE or not _rd:
		return
	if material: # fall back to plain alpha rather than compose a freed texture
		material.set_shader_parameter(&"scene_color_ready", false)
	_tex.texture_rd_rid = RID() # nothing may point at the copy once it is freed
	for rid in _pending + [_copy, _shader]: # freeing the shader frees its pipeline
		if rid.is_valid():
			_rd.free_rid(rid)


func _render_callback(type: int, render_data: RenderData) -> void:
	if _provided: # a look pass wrote the copy this frame
		_provided = false
		return
	var color := _target(type, render_data)
	if not color.is_valid():
		return
	var list := _rd.compute_list_begin()
	_rd.compute_list_bind_compute_pipeline(list, _pipeline)
	_rd.compute_list_bind_uniform_set(list, UniformSetCacheRD.get_cache(_shader, 0, [_image(0, color), _image(1, _copy)]), 0)
	_rd.compute_list_dispatch(list, ceili(_size.x / 8.0), ceili(_size.y / 8.0), 1)
	_rd.compute_list_end()


## For a look pass at PRE_TRANSPARENT ahead of this effect in the same Compositor (the demo's CelEffect), on the render
## thread in its _render_callback: the copy texture to write its finished image into as well, as it writes the
## colour buffer (same size and format). This effect then skips its own copy this frame. Invalid on frames that need
## no copy (no water in view, the effect disabled); the look pass then writes the colour buffer only.
func provide_copy(render_data: RenderData) -> RID:
	if not enabled or not _target(effect_callback_type, render_data).is_valid():
		return RID()
	_provided = true
	return _copy


## The colour buffer to copy this frame (invalid = no copy), with the copy texture made to match it.
func _target(type: int, render_data: RenderData) -> RID:
	if not _rd or type != effect_callback_type or (material and not material.get_meta(&"water_in_view", true)):
		return RID()
	var buffers := render_data.get_render_scene_buffers() as RenderSceneBuffersRD
	if not buffers:
		return RID()
	var size := buffers.get_internal_size()
	if size.x == 0 or size.y == 0:
		return RID()
	var color := buffers.get_color_layer(0)
	var format := _rd.texture_get_format(color).format
	if size != _size or format != _format:
		var fmt := RDTextureFormat.new()
		fmt.format = format
		fmt.width = size.x
		fmt.height = size.y
		fmt.usage_bits = RenderingDevice.TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice.TEXTURE_USAGE_STORAGE_BIT
		if _copy.is_valid():
			_pending.append(_copy)
		_copy = _rd.texture_create(fmt, RDTextureView.new())
		# Swap between frames: replacing the texture mid-frame drops the material's uniform set under the draws
		# already queued. Until then the water reads the old copy (or, at first, the fallback) for a frame.
		_swap.call_deferred(_copy)
		_size = size
		_format = format
	return color


## The material's texture now shows `copy`; the copies it replaced are freed after it.
func _swap(copy: RID) -> void:
	_tex.texture_rd_rid = copy
	_shown = true
	var old := _pending.slice(0, _pending.find(copy) if copy in _pending else _pending.size())
	_pending = _pending.slice(old.size())
	RenderingServer.call_on_render_thread(func() -> void:
		for rid in old:
			_rd.free_rid(rid))


## Before each frame: scene_color_ready on the material, set only when it changes.
func _push_ready() -> void:
	var ready := int(_shown and enabled)
	if material and ready != _ready_pushed:
		material.set_shader_parameter(&"scene_color_ready", ready == 1)
		_ready_pushed = ready


func _image(binding: int, rid: RID) -> RDUniform:
	var u := RDUniform.new()
	u.uniform_type = RenderingDevice.UNIFORM_TYPE_IMAGE
	u.binding = binding
	u.add_id(rid)
	return u
