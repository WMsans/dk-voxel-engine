// The VoxelWorld node's data, in one place. Everything the node schedules, caches or uploads lives here, so
// voxel_world.h can stay a thin public API and the .cpp files can work on one state object.
#pragma once
#include "fragment_core.h"
#include "voxel_fragment.h"
#include "voxel_volume.h"

#include <godot_cpp/classes/global_constants.hpp>
#include <godot_cpp/classes/image_texture3d.hpp>
#include <godot_cpp/classes/material.hpp>
#include <godot_cpp/classes/ref.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/texture2d_array.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/rid.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/transform3d.hpp>
#include <godot_cpp/variant/variant.hpp>
#include <godot_cpp/variant/vector3.hpp>
#include <godot_cpp/variant/vector3i.hpp>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace godot;

class VoxelGenerator;
class VoxelMaterialSet;
class VoxelWorld;

namespace dkv {

struct ChemState;

struct WorldState {
	// A chunk the node tracks: its render/physics RIDs, the version its mesh was built from, and its LOD.
	struct Chunk {
		ChunkKey key;
		RID mesh, instance, body, shape;
		int32_t vcap = 0, icap = 0; // the pooled mesh's vertex and index capacity
		Vector3 offset; // chunk origin in metres, relative to the world node (mesh vertices are chunk-relative)
		int8_t lod = -1; // LOD on screen, -1 = never meshed
		bool collision = false; // the mesh on screen was built with collision
		bool coll_dirty = false; // its collision faces wait in coll_queue: the body (if any) is the previous mesh's
		PackedVector3Array coll_faces; // the faces build_collisions() turns into the body
		bool skirts = false; // near field: the mesh on screen has skirts (see near_skirts)
		bool queued = false;
		bool gen_queued = false; // endless: a generate job for this chunk is on the worker queue
		uint8_t ready = 0; // endless: generated chunks in its 3x3x3 block; at 27 it can be meshed
		bool visible = true; // the chunk's visibility, its terrain and water instances' alike (show() in voxel_far.cpp)
		bool split = false; // far levels: its children are all meshed and drawn in its place
		bool out_of_reach = false; // far levels: generated but not meshed, because no viewer reached it yet
		uint32_t version = 1, queued_version = 0, applied_version = 0; // version bumps on every edit
		uint64_t chem_remesh_ms = 0; // the last chemistry remesh of this chunk, so a burning chunk trails the 4 Hz batch
		int32_t tris = 0;
		// The water surface: its own mesh and instance, rebuilt on every upload that has water, freed otherwise.
		// ponytail: water chunks are few, so no pooling; pool like terrain if bench_core shows upload stalls.
		RID wmesh, winstance;
		int8_t level = 0; // as Job::level: 0 = the near volume, k = far[k - 1]; water_chunks finds a chunk by it
		AABB waabb; // the water mesh's bounds, chunk-relative like its vertices
		int32_t wtris = 0;
	};
	// One viewer driving LOD, collision and (endless) streaming, in the world's local space.
	struct Viewer {
		Vector3 pos;
		Vector3i chunk = Vector3i(INT32_MAX, 0, 0);
		float view_distance = 160.0f;
		float vertical_view_distance = 96.0f;
		float collision_distance = 40.0f;
		float chemistry_distance = 20.0f; // only cells this close to a viewer are stepped
	};
	// An unloaded edited chunk, kept in memory until something generates it again.
	struct StoredChunk {
		uint32_t raw_size = 0;
		PackedByteArray data;
	};
	struct Job {
		uint64_t gen = 0; // the world generation that queued it; results from an older one are dropped
		bool is_gen = false; // endless: fill/restore a chunk instead of meshing it
		int8_t level = 0; // 0 = the near volume, k = far[k - 1]
		ChunkKey key;
		PackedByteArray stored;
		uint32_t stored_size = 0;
		String save_dir, gen_class; // snapshot at queue time: workers must not read the mutable members
		float prio = 0;
		int32_t index = -1;
		int8_t lod = 0;
		bool collision = false, urgent = false, skirts = false;
		uint32_t version = 0;
		// A live-fragment remesh: the parent core and its new pieces, in that order.
		std::vector<std::shared_ptr<dkv::FragmentCore>> cores;
		uint64_t fragment_id = 0; // 0 = a terrain chunk job
		uint64_t fragment_version = 0;
		bool operator<(const Job &o) const { return prio > o.prio; }
	};
	struct Result {
		Job job;
		bool has;
		MeshData mesh;
		std::vector<MeshData> frag_meshes; // one per Job::cores
		std::vector<std::vector<LocalBox>> frag_boxes;
		double ms;
	};

	std::unique_ptr<Volume> vol;
	// The chemistry Sim, its thread and the snapshot the node reads. ChemState is incomplete here, so the
	// destructor below is out of line, where voxel_chemistry.h is included.
	std::unique_ptr<ChemState> chem;
	bool chemistry_enabled = true;
	float flood_height = NAN; // global y of the water plane; NAN = none
	std::vector<Chunk> chunks; // bounded: one per chunk in the bounds, indexed as in the Volume
	// Per material id, from the set (apply_material_rules).
	PhysicalProps physical[256];
	std::unordered_map<uint64_t, Ref<VoxelFragment>> frag_refs; // every live fragment by id, tracked or not
	std::unordered_map<uint64_t, bool> frag_dirty; // chemistry changed this fragment's cells, a remesh is owed
	std::unordered_map<uint64_t, uint64_t> frag_chem_ms; // the last chemistry remesh of each fragment
	std::unordered_map<ChunkKey, int32_t, ChunkKeyHash> chunk_lookup; // endless: key -> index in chunks
	std::unordered_map<ChunkKey, StoredChunk, ChunkKeyHash> store; // endless: unloaded edits
	String save_directory; // empty = edits never reach disk; the unload store differs, the path is the same
	String generator_class; // `generator`'s class name in save headers, empty when there is none
	std::vector<Viewer> active_viewers;
	std::vector<Viewer> streamed_viewers; // endless: the viewers as the last stream_endless() loaded around them
	// Far field (endless only), the way voxy and VoxelLodTerrain do it: level k = 1..far_levels is a coarse copy of the
	// world, cell * 2^(k+1), filled straight from the generator and reaching view_distance * 2^k. A level-k chunk covers
	// whole level-(k-1) chunks (4x4x4 near chunks, then 2x2x2) and hands over to them once all are meshed (see
	// chunk_changed), so each level costs about the same and the view distance doubles per level. No collision, saves
	// or raycasts.
	struct FarLevel {
		std::unique_ptr<Volume> vol;
		std::unordered_map<ChunkKey, Chunk, ChunkKeyHash> chunks;
		std::vector<Vector3i> streamed_at; // the viewers' chunks at this level when it was last streamed
	};
	std::vector<FarLevel> far; // far[k - 1] = level k
	int far_levels = 6;
	bool need_far = false; // a far level still has to follow the viewers (stream_far does one level a frame)
	bool shown = true; // the node's is_visible_in_tree(), as the chunk instances last saw it
	std::shared_ptr<const Generator> active_generator; // rebuilt by ensure_volume(), read by the workers
	Ref<Material> material;
	Ref<Material> water_material; // the water surfaces' material
	int water_id = -1; // the material set's liquid (apply_material_rules), -1 = none
	// water_camera_in as last pushed (push_water_camera), and to which material, so an unchanged frame pushes nothing.
	struct WaterCamera {
		bool in = false;
		RID water_material;
		bool operator==(const WaterCamera &o) const { return in == o.in && water_material == o.water_material; }
	} water_camera_pushed;
	Ref<ShaderMaterial> fragment_material; // `material` in object space, made on first use (get_fragment_material)
	RID fragment_pushed; // the fragment material the arrays were last pushed to
	// Task 8: the snapshot's one RGBA8 cube and the world-space corner/size the shader maps it with, plus the
	// snapshot identity last uploaded (generation + content hash), so an unchanged snapshot is not re-uploaded.
	Ref<ImageTexture3D> chem_texture;
	Vector3 chem_origin;
	float chem_size = 0.0f;
	uint64_t chem_tex_gen = 0;
	uint64_t chem_tex_hash = 0;
	bool chem_tex_uploaded = false;
	std::vector<Ref<Image>> chem_slices; // reused upload staging, so a re-upload does not allocate `side` Images
	std::vector<PackedByteArray> chem_bytes;
	int chem_max_batch = 0; // test hook: most transitions any one frame has applied
	int chem_max_remesh = 0; // test hook: most chunk version bumps any one frame has made
	Ref<VoxelGenerator> generator;
	Ref<VoxelMaterialSet> material_set;
	float cell_size = 0.5f;
	Vector3i bounds_size = Vector3i(0, 0, 0); // chunks from the origin; zero = endless
	int threads = 0; // 0 = cores - 2, min 1
	float lod1_distance = 90, lod2_distance = 170, collision_distance = 40;
	uint32_t collision_layer = 1;
	bool expose_inner_material = true;
	uint64_t material_fingerprint = 0; // the texture identity the packed arrays were built from
	RID material_pushed; // the material the arrays were last pushed to
	// The packed arrays live here, not in the material: the RenderingServer only holds their RIDs, and keeping them out
	// of the ShaderMaterial's properties keeps the generated data out of any scene or .tres the material is saved in.
	Ref<Texture2DArray> material_arrays[4];

	// Chunks whose collision shape is behind their mesh. Building a Jolt trimesh costs ~1 ms a chunk and must
	// happen on the main thread, so build_collisions() works through these nearest-first within a frame budget,
	// the way Bananza's display-mesh updaters trail its edits; the render mesh never waits for it.
	std::vector<ChunkKey> coll_queue;
	// Chunk meshes are recycled, never reallocated per upload (Bananza keeps its display meshes in fixed unit
	// heaps): a freed chunk's mesh + instance wait here by capacity class, and uploads rewrite buffers in place.
	struct PooledMesh {
		RID mesh, instance;
		int32_t vcap = 0, icap = 0;
	};
	static constexpr int MESH_POOL_MAX = 4096;
	std::unordered_map<uint64_t, std::vector<PooledMesh>> mesh_pool;
	int mesh_pool_size = 0;
	uint64_t mesh_format = 0; // the surface format Godot stores for chunk meshes, read back from the first one
	std::priority_queue<Job> jobs;
	std::vector<Result> results;
	std::deque<Result> pending;
	std::mutex qm;
	std::condition_variable qcv;
	std::vector<std::thread> workers;
	bool quit = false;

	uint64_t generation = 0; // bumped by reset(): results queued before it are never applied
	bool need_scan = true; // a pass over every chunk is wanted: viewers moved or LOD settings changed
	size_t scan_left = 0, scan_pos = 0; // the pass in progress: chunks still to visit, and the next one
	std::vector<ChunkKey> rescan; // chunks to scan this frame: an edit's, and ones generated_changed() completed
	bool need_stream = true; // endless: viewers moved, so load/unload; a finished job alone only needs the mesh pass
	int64_t stat_tris = 0;
	int stat_meshes = 0, stat_bodies = 0, stat_jobs = 0;
	// The chunks with a water instance, as (level, key): is_water_in_view() walks these, not every chunk. Kept by
	// upload_water() and free_water(). ponytail: linear erase, water chunks are few; a set if that changes.
	std::vector<std::pair<int8_t, ChunkKey>> water_chunks;
	int64_t stat_water_tris = 0;
	double stat_ms = 0;

	int thread_count() const { return threads > 0 ? threads : MAX(1, (int)std::thread::hardware_concurrency() - 2); }
	// The wanted LOD for a distance, the one definition scan() and is_area_ready() share.
	int lod_at(float d) const { return d < lod1_distance ? 0 : d < lod2_distance ? 1 : 2; }

	// Chunk index <-> chunk coordinate, for the bounded world ensure_volume() builds.
	int ncx() const { return vol->bmax[0] - vol->bmin[0]; }
	int ncy() const { return vol->bmax[1] - vol->bmin[1]; }
	int ncz() const { return vol->bmax[2] - vol->bmin[2]; }
	int chunk_index(int x, int y, int z) const { return ((int)((size_t)(z - vol->bmin[2]) * ncy() + (y - vol->bmin[1])) * ncx() + (x - vol->bmin[0])); }
	Transform3D chunk_transform(const Transform3D &gx, const Chunk &c) const { return gx * Transform3D(Basis(), c.offset); }
	~WorldState();
};

// voxel_chunks.cpp: chunk RID lifecycle.
void free_chunk(WorldState &st, WorldState::Chunk &c, bool body_only = false);
void free_mesh_pool(WorldState &st); // frees the recycled meshes: on reset, on leaving the world, at exit
// Draws the mesh now; with `collision`, queues its faces for build_collisions().
void upload_chunk(WorldState &st, VoxelWorld &world, WorldState::Chunk &c, const MeshData &m, const Transform3D &xf, bool collision);
// Builds queued collision shapes, nearest to a viewer first, until `budget_usec` has passed since `start_usec`
// (at least one). Returns how many are still queued.
int build_collisions(WorldState &st, VoxelWorld &world, uint64_t start_usec, uint64_t budget_usec);

// voxel_stream.cpp: viewers, streaming, LOD scanning and the worker pool.
void update_viewers(WorldState &st, VoxelWorld &world);
// Streams (endless), scans the chunks in `rescan`, then continues the pass over every chunk for up to
// `budget_usec` (0 = finish it).
void scan(WorldState &st, uint64_t budget_usec = 0);
void stream_endless(WorldState &st);
// Endless: chunk `key` was just generated (+1) or is about to be unloaded (-1). Keeps every neighbour's `ready`
// count, and rescans each chunk whose block this completes, so new terrain queues the frame it can, without a
// pass over every loaded chunk.
void generated_changed(WorldState &st, const ChunkKey &key, int delta);
void worker(WorldState &st);
void start_workers(WorldState &st);
void stop_workers(WorldState &st);
// voxel_far.cpp: the far-field levels and which level's chunk is on screen.
void create_far(WorldState &st);
void free_far(WorldState &st);
bool stream_far(WorldState &st); // restreams the finest level whose viewers moved; false = all levels follow
void queue_far_mesh(WorldState &st, int k, const ChunkKey &key, std::vector<WorldState::Job> &out);
void push_jobs(WorldState &st, std::vector<WorldState::Job> &jobs);
void apply_far(WorldState &st, VoxelWorld &world, const Transform3D &gx, WorldState::Result &r);
// A level-k chunk was meshed (pass it as `c`) or unloaded: puts the right level on screen there.
void chunk_changed(WorldState &st, int k, const ChunkKey &key, WorldState::Chunk *c = nullptr);
void refresh_visibility(WorldState &st); // after st.shown changed
// A level-k chunk and its 26 neighbours are generated, read from the main thread's own records (an entry that
// is not gen_queued). Never the volume's lock: workers hold it shared while meshing, and one waiting to insert a
// chunk would block the main thread behind every mesh job in flight.
bool neighbors_generated(WorldState &st, int k, const ChunkKey &key);
// A near chunk needs skirts only where it meets a level-1 chunk drawn coarse: near seams are bit-exact, and a skirt
// there only pokes through thin dug walls and shows from inside the ground.
bool near_skirts(const WorldState &st, const ChunkKey &key);
int visibility_errors(WorldState &st); // chunks whose visibility differs from a from-scratch recomputation; for tests

// voxel_save.cpp: one file per modified chunk, the in-memory store, and the flush.
String chunk_file_path(const ChunkKey &key, const String &dir);
bool write_chunk_file(WorldState &st, const ChunkKey &key, const uint8_t *data, size_t size);
bool read_chunk_file(WorldState &st, const ChunkKey &key, const String &dir, const String &gen_class, std::vector<uint8_t> &out);
void store_chunk(WorldState &st, const ChunkKey &key, bool try_disk = true);
Error save_world(WorldState &st);

} // namespace dkv
