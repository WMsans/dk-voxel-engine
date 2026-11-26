class_name VoxelFlames
extends GPUParticles3D
## One flame emitter for every burning cell around the camera. `world.get_burning_points` samples them ten
## times a second and each point becomes one particle.
##
## `emitting` stays off: it would also spray a stream of particles at the node itself. Manual emission is in
## world space (`local_coords` off), so a burning point is passed as it is; only the culling box is node-local.

const SAMPLE_SECONDS := 0.1 ## as the plan asks: ten samples a second
const REACH := 24.0 ## metres around the camera to look for fire
const MAX_POINTS := 96 ## burning cells sampled per tick; the node's `amount` covers a few ticks of them

@export var world: VoxelWorld
@export var camera: Camera3D

var _clock := 0.0


func _process(dt: float) -> void:
	_clock += dt
	if _clock < SAMPLE_SECONDS or world == null or camera == null:
		return
	_clock = 0.0
	var at := camera.global_position
	var box := AABB(at - Vector3.ONE * REACH, Vector3.ONE * REACH * 2.0)
	visibility_aabb = AABB(to_local(box.position), box.size) # the camera roams; keep the culling box on it
	for p in world.get_burning_points(box, MAX_POINTS):
		var lift := randf_range(1.2, 2.2)
		emit_particle(Transform3D(Basis(), p), Vector3(randf_range(-0.4, 0.4), lift, randf_range(-0.4, 0.4)),
				Color(1.0, randf_range(0.35, 0.7), 0.1), Color(1, 1, 1, 1),
				EMIT_FLAG_POSITION | EMIT_FLAG_VELOCITY | EMIT_FLAG_COLOR)
