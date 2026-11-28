extends WorldEnvironment
## The demo's WorldEnvironment: at start, each enabled CelEffect in its compositor lights the scene its way
## (CelEffect.light). With none enabled the scene keeps the PBR light it is saved with.

@export var world: VoxelWorld
@export var sun: DirectionalLight3D


func _ready() -> void:
	for e in compositor.compositor_effects:
		if e is CelEffect and e.enabled:
			e.light(world.material, sun, environment)
