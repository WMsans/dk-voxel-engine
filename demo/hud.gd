extends CanvasLayer
## Engine stats, the controls, the gold dug and the crosshair.

## The material id that counts as gold.
@export var gold_material := 5
@export var world: VoxelWorld
@export var player: FlyWalkController
@export var tools: VoxelTools
@export var grab: VoxelGrab
## main.gd, for the profile name.
@export var demo: Node

var gold := 0.0 ## m³ of gold_material dug

@onready var status: Label = $Status


func _ready() -> void:
	tools.dug.connect(func(result: Dictionary, _at: Vector3, _f: float, _r: float) -> void:
		gold += result.get("removed", {}).get(gold_material, 0.0))


func _process(_dt: float) -> void:
	var s := world.get_stats()
	var mat: VoxelMaterialDef = world.material_set.materials[tools.build_mat]
	var controls := "HOLDING: LMB throw  RMB fuse into surface  G drop" if grab.is_holding() else "LMB dig  RMB build  G tear off  Q smooth  E block  F bomb  wheel size  1-6 material  - water  7 fire  8 frost  9 splash  0 lightning"
	status.text = "%d fps   %.2fM tris   %d chunk meshes   %d colliders   %d chunks   %d queued   %.2f ms/chunk on %d threads\n" % [
		Engine.get_frames_per_second(), s.triangles / 1e6, s.meshes, s.bodies, s.chunks, s.pending, s.mesh_ms, s.threads]
	status.text += "brush %.1f m   build: %s   gold: %.1f m³%s\n%s  V fly  R new world  P profile: %s" % [
		tools.brush, mat.name, gold, "   [FLY]" if player.fly else "", controls, demo.profile]
