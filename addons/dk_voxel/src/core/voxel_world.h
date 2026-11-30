// VoxelWorld: Godot node around dkv::Volume. Worker threads mesh 16^3-cell chunks nearest-first; the main
// thread uploads results to the RenderingServer and (near the viewer) to static trimesh bodies.
#pragma once
#include "core/chemistry/sim.h"
#include "voxel_fragment.h"
#include "voxel_materials.h"
#include "voxel_resources.h"
#include "voxel_world_state.h"

#include <godot_cpp/classes/array_mesh.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/mesh.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/color.hpp>

#include <memory>
#include <array>
#include <vector>

using namespace godot;

class VoxelWorld : public Node3D {
	GDCLASS(VoxelWorld, Node3D)

	friend class VoxelFragment; // pose() reads the world transform; dig() queues the remesh job

	struct FragmentTrack {
		ObjectID node;
		Ref<VoxelFragment> fragment;
		int body = 0;
		dkv::Pose last_pose; // the pose last handed to the chemistry thread
		bool pose_valid = false;
		bool chem_live = false; // the last snapshot had cell state for it
	};
	std::vector<FragmentTrack> tracks;
	// A fragment remesh in flight: the parent and its new pieces, and the dig result to announce when it lands.
	struct FragJob {
		uint64_t gen = 0;
		uint64_t id = 0;
		uint64_t version = 0;
		Ref<VoxelFragment> parent;
		std::vector<Ref<VoxelFragment>> pieces;
		Dictionary result;
	};
	struct Blast {
		Vector3 at; // global
		uint8_t material;
	};
	std::vector<Blast> blasts; // explosive cells whose fuse ran out, set off a few a frame
	std::vector<FragJob> frag_jobs;
	std::vector<dkv::WorldState::Result> frag_results; // finished fragment meshes, nearest first, 2 ms a frame
	uint64_t next_fragment_id = 1;

	std::unique_ptr<dkv::WorldState> st;

	// Edits and queries are legal before the node enters the tree (e.g. while a level is being built).
	Transform3D gx() const { return is_inside_tree() ? get_global_transform() : get_transform(); }

	// Builds the Volume from the properties on first use: first edit, query or _ready. Bounded worlds are
	// generated synchronously; endless worlds start empty (streaming arrives in Task 5).
	void ensure_volume();

	dkv::WorldState::Chunk *find_chunk(int cx, int cy, int cz);

	// Keeps an edited chunk that is about to be unloaded: on disk when save_directory is set, else (or when
	// the write fails) compressed in `store`. `try_disk` is false when a write was just attempted and failed.



	void apply(dkv::WorldState::Result &r);
	// A finished fragment mesh: the parent takes it only when its version is current; pieces are emitted once.
	void apply_fragment(dkv::WorldState::Result &r);
	// Uploads finished fragment meshes nearest viewer first, at most `budget_usec` (at least one).
	void apply_fragment_results(uint64_t start_usec, uint64_t budget_usec);
	// Queues one urgent remesh job for a parent and its new pieces, and keeps the result to announce.
	void queue_fragment_job(const Ref<VoxelFragment> &parent, const Dictionary &result, const std::vector<Ref<VoxelFragment>> &pieces);
	// Re-packs the textures and re-applies hardness when the material set or any def in it changes.
	void _materials_changed();

	Dictionary do_edit(dkv::Shape s, dkv::Mode m, const Transform3D &xf, Vector3 half, int mat, int power, float strength, bool sharp, const dkv::SdfGrid *grid = nullptr);
	Dictionary do_grid(const dkv::SdfGrid &g, dkv::Mode m, int mat, int power); // an edit shaped by a volume-space grid

	// Chemistry once a frame: pushes the viewers' zones, takes the last snapshot and gathers its transitions
	// every CHEM_APPLY_SECONDS, then drains that batch a bounded slice per frame so no frame pays it all. The
	// snapshot's texels become the terrain shader's one 3D cube, uploaded only when the generation or the
	// content changed.
	void chem_process(double delta);
	void update_chemistry_texture();
	void apply_chem_changes();
	void drain_chem_remesh();
	void drain_explosions();
	// Follows each tracked fragment's body to its node and applies the snapshot (when `took` is true) to it;
	// a freed node is dropped quietly. Emits fragment_burned_out once for a fragment chemistry emptied.
	void process_fragments(bool took);
	// Applies the chemistry transitions gathered for one fragment, then (at most every 0.5 s) splits and queues
	// its remesh. Returns true when the fragment has no cells left.
	bool apply_fragment_chem(VoxelFragment &f);
	// Splits a fragment, creates its pieces, seeds their chemistry from the snapshot and returns them.
	struct FragSplit {
		std::vector<Ref<VoxelFragment>> pieces;
		std::array<float, 256> slivers{}; // m^3 per material of the components under 8 cells
		std::array<float, 256> removed{}; // m^3 per material past the 256-component cap
	};
	FragSplit split_fragment(VoxelFragment &f);
	// Drops a fragment chemistry emptied: untracks it, removes its chemistry and emits fragment_burned_out once.
	void burn_out(VoxelFragment &f);
	// Queues the remesh of every fragment whose chemistry changed, at most one per fragment per 0.5 s.
	void process_fragment_remesh();
	// Seeds a fragment's chemistry from the snapshot's terrain cells inside its core (a tear).
	std::vector<dkv::chem::SeedCell> tear_seeds(const VoxelFragment &f) const;
	// The latest-value pose of a live fragment, for get_burning_points and the queries.
	bool fragment_pose(uint64_t id, dkv::Pose &out) const;
	// Pushes water_camera_in (the active camera is in water) to `water_material`; nothing when unchanged.
	void push_water_camera();
	// Before each frame is drawn: publishes is_water_in_view() on water_material as meta "water_in_view", which
	// VoxelSceneColorEffect reads to skip its copy on dry frames. At draw time, so the camera has moved already.
	void publish_water_in_view();

protected:
	static void _bind_methods();

	void _notification(int what);

public:
	VoxelWorld();
	~VoxelWorld();

	void _ready() override;
	void _process(double) override;

	// Rebuild the volume from the current properties: applies the generator and the material set again.
	void reset();

	// Digs a sphere of `power` out of the terrain and every tracked piece it reaches, leaves `heat` degrees of fire
	// behind for a moment (lighting what burns, the next explosive included; 0 = none) and emits `exploded`.
	// Returns the terrain's edit dictionary, the pieces' removed material added in.
	Dictionary explode(Vector3 center, float radius, int power = 1, float heat = 800.0f);
	// A blow of `impulse` N*s at a point of the terrain: material whose shatter_impulse it reaches breaks away.
	Dictionary impact(Vector3 position, float impulse);

	// Writes every modified loaded chunk and every unloaded stored edit to save_directory, then clears the
	// modified flags. A no-op returning OK when save_directory is empty.
	Error save();

	Dictionary dig_sphere(Vector3 c, float r, int power);
	Dictionary build_sphere(Vector3 c, float r, int mat);
	Dictionary smooth_sphere(Vector3 c, float r, float strength, int power);
	Dictionary build_box(const Transform3D &xf, Vector3 half, int mat, bool sharp);
	Dictionary dig_box(const Transform3D &xf, Vector3 half, int power, bool sharp);
	Dictionary build_cylinder(const Transform3D &xf, float r, float hh, int mat, bool sharp);
	Dictionary dig_cylinder(const Transform3D &xf, float r, float hh, int power, bool sharp);
	// Voxelizes the mesh's triangles (placed by `xf`, scale included) and builds the solid they enclose.
	// Closed, consistently wound shells; overlapping ones union. Parts thinner than about a cell vanish.
	Dictionary build_mesh(const Ref<Mesh> &mesh, const Transform3D &xf, int mat);
	// Cuts a rough ball out of the terrain and returns it as a fragment; null when it held (almost) nothing
	// breakable. Voxels harder than `power` stay in the world.
	Ref<VoxelFragment> tear_sphere(Vector3 center, float radius, int power);
	// Cuts a box out of the terrain and returns it as a fragment; half extents up to 8 m. Null when it held
	// (almost) nothing breakable, or a half extent is out of range.
	Ref<VoxelFragment> tear_box(const Transform3D &xf, Vector3 half, int power);
	// The tracked fragments whose mesh bounds intersect `aabb` (global).
	TypedArray<VoxelFragment> get_fragments_in(const AABB &aabb);
	// True when the two tracked fragments' surfaces touch (the contact probe).
	bool fragments_touch(const Ref<VoxelFragment> &a, const Ref<VoxelFragment> &b);
	// Whether a tracked fragment touches the terrain's solid voxels, where it is now.
	bool is_fragment_grounded(const Ref<VoxelFragment> &f);
	// Builds the fragment back into the terrain, its centre of mass at xf.origin, turned by xf.basis.
	Dictionary merge_fragment(const Ref<VoxelFragment> &fragment, const Transform3D &xf);
	// Ties a fragment's chemistry to a body's node from now on: the body follows the node every frame and its
	// state comes back on the fragment. Tracking the same fragment again replaces the old body.
	void track_fragment(const Ref<VoxelFragment> &fragment, Node3D *node);
	void untrack_fragment(const Ref<VoxelFragment> &fragment);
	// Drops a piece without fusing it: untracked, its chemistry removed and its fragment/host gone. The game owns
	// the body from then on. Fusing is merge_fragment, which drops the piece itself.
	void release_fragment(const Ref<VoxelFragment> &fragment);
	// True while the world follows the fragment's body (for a game's own bookkeeping and for tests).
	bool is_fragment_tracked(const Ref<VoxelFragment> &fragment) const;
	// The terrain material with its texture projection in object space, for meshes of fragments on moving
	// bodies. A copy whose shader variant declares the instance uniform. Follows the material set; a material
	// that is not a ShaderMaterial is returned as it is.
	Ref<Material> get_fragment_material();

	// Marches the voxel field itself, so it works before (and beyond where) collision exists.
	// hit_liquid: also stops at water, returning the water id as the material.
	Dictionary raycast(Vector3 origin, Vector3 dir, float max_dist, bool hit_liquid = false);
	bool is_in_liquid(Vector3 p);
	// A shown water surface's bounds intersect the active camera's frustum.
	bool is_water_in_view();
	float get_liquid_level(Vector3 p); // world-space y of the water surface above p, NaN when p is not in water
	int get_water_id() const { return st->water_id; }
	float get_density(Vector3 p);

	// Chemistry. An element pulls the fields of every solid cell its shape covers towards `values` (field name ->
	// target: temperature, wetness, charge, fire_strength, burn), for `lifetime` seconds at `rate` per second. The
	// id comes back at once; an unknown field name is reported and ignored. A lifetime <= 0 returns -1.
	int add_element_sphere(Vector3 center, float radius, const Dictionary &values, float lifetime, float rate = 4.0);
	int add_element_box(const Transform3D &xf, Vector3 half, const Dictionary &values, float lifetime, float rate = 4.0);
	void move_element(int id, const Transform3D &xf);
	void remove_element(int id);
	// The fields at a point: {temperature (absolute), wetness, charge, fire_strength, burning}. Decoded from the
	// last snapshot's sparse cells; outside them the point is at rest. fire_strength is the strength while
	// burning: a non-burning cell that merely holds an offer reads 0, because the cube does not carry a separate offer.
	Dictionary get_chemistry(Vector3 pos);
	// Burning cell centres inside `aabb` (global), for a game's flames and smoke.
	PackedVector3Array get_burning_points(const AABB &aabb, int max_points = 256);
	// The one RGBA8 chemistry cube the terrain shader samples, for tests. Null until a tick has a viewer's zone.
	Ref<Texture3D> get_chemistry_texture() const { return st->chem_texture; }
	// Test hook: the most transitions any one frame has applied since the world was made.
	int get_chem_max_batch() const { return st->chem_max_batch; }
	// Test hook: the most chemistry chunk remeshes any one frame has queued since the world was made.
	int get_chem_max_remesh() const { return st->chem_max_remesh; }
	// True when every chunk under `aabb` (global) is loaded and meshed at its wanted LOD, and, with
	// `need_collision`, has a body unless it has no surface.
	bool is_area_ready(const AABB &aabb, bool need_collision = true);
	void set_lod_error(int lod, float e);
	Vector3 get_world_size() const;
	int get_pending_count();
	Dictionary get_stats();
	// Test hook: chunks whose on-screen state differs from a from-scratch pass over every level. Always 0.
	int get_visibility_errors() { return dkv::visibility_errors(*st); }

	void set_material(const Ref<Material> &m);
	Ref<Material> get_material() const { return st->material; }
	// The packed material textures the shader samples: 0 albedo, 1 normal, 2 roughness, 3 AO (one layer per id).
	Ref<Texture2DArray> get_material_array(int kind) const { return kind >= 0 && kind < 4 ? st->material_arrays[kind] : Ref<Texture2DArray>(); }
	void set_water_material(const Ref<Material> &m);
	Ref<Material> get_water_material() const { return st->water_material; }
	void set_generator(const Ref<VoxelGenerator> &g);
	Ref<VoxelGenerator> get_generator() const { return st->generator; }
	void set_save_directory(const String &v) { st->save_directory = v; }
	String get_save_directory() const { return st->save_directory; }
	// Digs turn carved voxels into their material's inner_material. Turn off while authoring with digs.
	void set_expose_inner_material(bool v) {
		st->expose_inner_material = v;
		if (st->vol) st->vol->expose_inner = v;
	}
	bool get_expose_inner_material() const { return st->expose_inner_material; }
	void set_material_set(const Ref<VoxelMaterialSet> &s);
	Ref<VoxelMaterialSet> get_material_set() const { return st->material_set; }
	void set_cell_size(float v) { st->cell_size = v; }
	float get_cell_size() const { return st->cell_size; }
	void set_chemistry_enabled(bool v) { st->chemistry_enabled = v; }
	bool get_chemistry_enabled() const { return st->chemistry_enabled; }
	// A global water plane at this y (NAN = none): cells below it count as touching water, so a fire drowns.
	void set_flood_height(float v);
	float get_flood_height() const { return st->flood_height; }
	// The world's resting temperature, the chemistry tick rate (Hz) and how many cells a charge front moves per tick.
	void set_ambient_temperature(float v);
	float get_ambient_temperature() const;
	void set_chemistry_rate(float v);
	float get_chemistry_rate() const;
	void set_charge_speed(float v);
	float get_charge_speed() const;
	void set_bounds_size(const Vector3i &v) { st->bounds_size = v; }
	Vector3i get_bounds_size() const { return st->bounds_size; }
	void set_threads(int v) { st->threads = v; }
	int get_threads() const { return st->threads; }
	void set_lod1_distance(float v);
	float get_lod1_distance() const { return st->lod1_distance; }
	void set_lod2_distance(float v);
	float get_lod2_distance() const { return st->lod2_distance; }
	void set_collision_distance(float v);
	float get_collision_distance() const { return st->collision_distance; }
	void set_collision_layer(uint32_t v);
	uint32_t get_collision_layer() const { return st->collision_layer; }
	// Coarse far-field levels (endless worlds): each doubles the view distance. 0 = off. Applies on reset().
	void set_far_levels(int v) { st->far_levels = v; }
	int get_far_levels() const { return st->far_levels; }
};
