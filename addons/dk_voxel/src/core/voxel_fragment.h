// A torn voxel fragment: a live FragmentCore in its own local frame, the mesh and collision boxes the main
// thread shows, and the tracked body node it follows. The core is Godot-free; this class is the Godot side.
#pragma once
#include "core/chemistry/sim.h"
#include "fragment_core.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/collision_object3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/core/object_id.hpp>
#include <godot_cpp/variant/aabb.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/typed_array.hpp>
#include <godot_cpp/variant/vector3.hpp>

#include <memory>
#include <vector>

using namespace godot;

class VoxelWorld;

class VoxelFragment : public RefCounted {
	GDCLASS(VoxelFragment, RefCounted)

protected:
	static void _bind_methods();

public:
	dkv::SdfGrid grid; // volume space, at the place it was torn from (kept for saves and older callers)
	dkv::Vec3 pivot; // centre of mass, volume space, when torn
	Vector3 center; // centre of mass, global, when torn
	float volume = 0; // m^3, current
	float initial_volume = 0; // m^3 at tear/split: when a fire is down to two fifths of it, the rest is stranded
	Dictionary materials; // material id -> m^3, current
	Ref<ArrayMesh> mesh;
	std::shared_ptr<dkv::FragmentCore> core; // the live voxels; null only for a fragment torn before this task
	dkv::Vec3 com; // current centre of mass, local
	std::vector<dkv::LocalBox> boxes; // local, current; empty = uncarved, use the hull
	bool carved = false; // a successful dig happened: collision is boxes from now on
	uint64_t id = 0; // the world's fragment id, for the worker jobs
	uint64_t version = 0; // bumped by every dig; a stale mesh result is dropped
	// Chemical state of the whole piece, updated from each snapshot; absolute, like a body's.
	float temperature = 0.0f, wetness = 0.0f, charge = 0.0f, fire_strength = 0.0f, burn = 0.0f;
	bool burning = false;
	bool ever_burning = false; // a fire has been seen: the cleanup may finish a stranded piece
	// The snapshot cells the fragment was born with (tear or split), so a merge before its first tick still
	// carries the state. The live per-cell state is in the world's snapshot after that.
	std::vector<dkv::chem::SeedCell> chem_seed;

	// The body this fragment follows, and the world it was torn from. Empty/null when untracked.
	ObjectID node;
	VoxelWorld *world = nullptr;
	// The tracked body node, or null when untracked/freed.
	Node3D *node3d() const;

	Ref<ArrayMesh> get_mesh() const { return mesh; }
	Vector3 get_center() const { return center; }
	float get_volume() const { return volume; }
	Dictionary get_materials() const { return materials; }
	float get_temperature() const { return temperature; }
	float get_wetness() const { return wetness; }
	float get_charge() const { return charge; }
	bool is_burning() const { return burning; }
	Color get_chem_color() const;
	// The fields at a global point, with the same keys as VoxelWorld.get_chemistry.
	Dictionary get_chemistry(Vector3 global_pos) const;

	// Local -> world-volume space, orthonormalized (a body's scale is ignored). Identity when untracked.
	dkv::Pose pose() const;
	// The current centre of mass in the local frame, for a game's body settings.
	Vector3 get_center_of_mass() const;
	// The merged collision boxes in the local frame; empty while uncarved.
	TypedArray<AABB> get_collision_boxes() const;
	// The density at a global point, 0..1; 0 when untracked.
	float get_density(Vector3 global_pos) const;

	// Carves a sphere/box through the live core, then splits and queues the remesh. The dictionary is shaped
	// like VoxelWorld::dig_sphere's, plus "empty".
	Dictionary dig_sphere(Vector3 global_center, float radius, int power = 0);
	Dictionary dig_box(const Transform3D &global_xf, Vector3 half, int power = 0, bool sharp = false);
	// Rewrites a CollisionObject3D's shapes from the current mesh (uncarved) or boxes (carved). The body's
	// velocity and its CollisionShape3D children survive.
	void update_body(CollisionObject3D *body);

	// Fills `mesh` from a worker's MeshData (local frame).
	void set_mesh_data(const dkv::MeshData &m);
	// Recomputes volume, materials and the local centre of mass from the core.
	void refresh_state();

private:
	Dictionary dig(dkv::Shape s, const Transform3D &global_xf, Vector3 half, int power, bool sharp);
};