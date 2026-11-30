// The Godot side of chemistry: the SimSet on its own thread, the element and fragment op queues, and the
// snapshot the main thread reads. The sim never touches a RID or a Variant; the main thread never waits on a
// tick except where it says so (reset, free and predelete join the thread before the Volume goes).
#pragma once
#include "core/chemistry/sim_set.h"
#include "core/fragment_core.h"
#include "voxel_volume.h"

#include <godot_cpp/variant/vector3.hpp>
#include <godot_cpp/variant/vector3i.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace godot;

namespace dkv {

// The one RGBA8 encoding. The shader cube's texels and a fragment's per-vertex CUSTOM0 attribute (and its
// get_vertex_chemistry test hook) are these same bytes: R temperature over -64..956 C, G wetness, B fire
// (0 = not burning, else at least 1), A charge.
namespace chem_tex {
inline uint8_t temperature(float t) {
	const float v = std::round((t + 64.0f) / 4.0f);
	return v <= 0.0f ? 0 : v >= 255.0f ? 255 : (uint8_t)v;
}
inline float temperature_from(uint8_t r) { return r * 4.0f - 64.0f; }
inline uint8_t unit(float v) {
	const float e = std::round(v * 255.0f);
	return e <= 0.0f ? 0 : e >= 255.0f ? 255 : (uint8_t)e;
}
inline float unit_from(uint8_t v) { return v / 255.0f; }
inline uint8_t fire(float burn, float strength) { return burn > 0.0f ? (uint8_t)std::max(1.0f, std::min(255.0f, std::round(strength * 255.0f))) : 0; }
} // namespace chem_tex

struct ChemState {
	// Everything the sim copies from the world: the material set's chemistry table and the world's ambient and
	// charge speed. One struct, so a change is one handoff.
	struct WorldProps {
		chem::MaterialProps props[256];
		float ambient = 20.0f;
		float charge_speed = 8.0f;
		int water_id = -1; // Volume::water_id
		bool flood = false; // a global water plane over the terrain (VoxelWorld::flood_height)
		Vec3 flood_up; // terrain-volume space, not necessarily unit
		float flood_height = 0.0f;
		Vec3 up{0, 1, 0}; // terrain-volume space, not necessarily unit
	};

	// One transition, tagged with the fragment it belongs to (0 = terrain).
	struct PendingChange {
		int fragment = 0;
		chem::CellChange c;
	};

	// One tick's outputs: transitions, the shader's cube and the queries' sparse cells. Handed over by swap, so
	// neither thread waits on the other.
	struct Snapshot {
		struct Piece {
			std::vector<chem::SeedCell> cells; // local sample coords, sorted by cell_key
			float temperature = 0.0f, wetness = 0.0f, charge = 0.0f, fire_strength = 0.0f, burn = 0.0f;
			bool burning = false;
			const chem::SeedCell *find(uint64_t key) const;
		};

		uint64_t gen = 0; // the world generation that produced it; another generation's data is dropped
		uint64_t op_seq = 0; // highest queued op sequence applied before this snapshot
		std::vector<chem::CellChange> changes; // terrain transitions
		std::unordered_map<int, std::vector<chem::CellChange>> fragment_changes; // per tracked fragment id
		std::vector<uint8_t> tex; // RGBA8, tex_side^3 * 4 bytes, x fastest
		Vector3i tex_origin; // the cell coordinate (not metres) of tex[0]
		int tex_side = 0;
		uint64_t tex_hash = 0; // FNV-1a of `tex`, so an unchanged snapshot is not re-uploaded
		bool tex_changed = false; // false between 2 Hz cube fills: main thread keeps its current cube
		std::vector<Vector3> burning; // volume space, cell centres
		// Sparse active cells: the deviations of every cell that holds state. The queries read these, so they
		// are right at any viewer; the cube is for the shader only.
		std::unordered_map<uint64_t, chem::SeedCell> cells; // terrain, volume cell coords
		std::unordered_map<int, Piece> pieces; // active fragments: sorted local cells + summary

		void swap_state(Snapshot &o) {
			std::swap(gen, o.gen);
			std::swap(op_seq, o.op_seq);
			changes.swap(o.changes);
			fragment_changes.swap(o.fragment_changes);
			burning.swap(o.burning);
			cells.swap(o.cells);
			pieces.swap(o.pieces);
		}
		void swap_cube(Snapshot &o) {
			tex.swap(o.tex);
			std::swap(tex_origin, o.tex_origin);
			std::swap(tex_side, o.tex_side);
			std::swap(tex_hash, o.tex_hash);
			std::swap(tex_changed, o.tex_changed);
		}
	};

	ChemState();
	~ChemState();

	// Main thread. start() joins any running thread first and builds a fresh SimSet, so a reset never carries
	// state across. stop() is idempotent.
	void start(const Volume &vol, uint64_t gen);
	void stop();
	void set_rate(float hz); // clamped to 0.1..60 Hz: a higher rate busy-loops the tick, cube hash and upload
	void set_zones(const std::vector<chem::Zone> &zones);
	void set_material_props(const chem::MaterialProps table[256]); // copies into `props` and queues the update
	void set_ambient(float v);
	void set_charge_speed(float v);
	// The global water plane, in terrain-volume space (up not necessarily unit). NAN height = none.
	void set_flood(const Vec3 &up, float height);
	// World up in terrain-volume space (not necessarily unit).
	void set_up(const Vec3 &up);
	// The viewer the shader cube follows (volume space); `have` false = the first viewer.
	void set_focus(const Vec3 &pos, bool have);

	int add_element(const chem::Element &e); // hands the id out here, so the call returns at once
	void move_element(int id, const Vec3 &center, const float basis[9]);
	void remove_element(int id);

	// A tracked fragment's per-cell chemistry. put() seeds it from the snapshot cells the caller gathered;
	// move() is a latest-value map (the thread reads it each tick), remove() is an op.
	void put_fragment(int id, std::shared_ptr<FragmentCore> core, const Pose &pose, std::vector<chem::SeedCell> seed);
	void move_fragment(int id, const Pose &pose);
	void move_fragments(const std::vector<std::pair<int, Pose>> &moves);
	void remove_fragment(int id);
	uint64_t queued_op_seq() const { return next_op_seq; }
	void seed_terrain(std::vector<chem::SeedCell> seed); // applied by the terrain's next begin()
	bool fragment_pose(int id, Pose &out) const; // the latest-value pose, main thread

	// Takes the newest snapshot into `latest`; false when there is none or it belongs to another generation.
	bool take(uint64_t gen);

	float get_rate() const { return rate; }
	WorldProps props; // main-thread copy: get_chemistry's rest values, and what start() hands the new Sim
	Snapshot latest; // main thread only: the last accepted snapshot (texture, sparse cells, transitions)
	std::vector<PendingChange> pending; // terrain transitions waiting for the next apply
	std::vector<PendingChange> gathered; // terrain transitions from snapshots, swapped into `pending` every 0.25 s
	// Fragment transitions have their own queue: a large terrain fire must not push them back, and the swap above
	// keeps `pending` to one gather. Each fragment cell is queued once (the sim's `removing` set), so this is
	// bounded by the live fragment cells.
	std::vector<PendingChange> frag_pending;
	std::vector<PendingChange> gathered_frags; // fragment transitions from snapshots, moved every 0.25 s
	// Chunks whose version waits for its bump: at most CHEM_REMESH_MAX are bumped a frame, so a batch's
	// remesh and collision rebuild are spread rather than landing on one frame. A chunk already queued is
	// not queued again; its remesh reads the volume when it finally runs, so it sees the newest change.
	std::vector<ChunkKey> remesh;
	std::unordered_set<ChunkKey, ChunkKeyHash> remesh_set;
	float apply_t = 0.0f; // seconds since the last gather
	// The batch being drained: the edit extent (cell coords) and removed volumes, emitted as one edit when
	// the last slice has been applied.
	int drain_min[3] = {0, 0, 0}, drain_max[3] = {0, 0, 0};
	int drain_cmin[3] = {0, 0, 0}, drain_cmax[3] = {0, 0, 0}; // the chunks the applied slices touched
	bool drain_have = false; // a slice has set the extent
	bool drain_chunk_have = false; // an applied slice has set the chunk extent
	bool drain_changed = false; // apply_cells changed the volume
	float drain_removed[256] = {};
	std::atomic<int> last_stepped{0}; // fragments the last tick stepped, for get_stats()
	std::atomic<double> tick_ms{0.0}; // the last tick's thread time, for get_stats()
	std::atomic<float> last_dt{0.0f}; // the last tick's dt, for get_stats().chem_dt

private:
	struct Op {
		enum Kind : uint8_t { ADD_ELEMENT, MOVE_ELEMENT, REMOVE_ELEMENT, PUT_FRAGMENT, REMOVE_FRAGMENT, SEED_TERRAIN } kind = ADD_ELEMENT;
		uint64_t gen = 0; // queued for a generation that a reset() dropped: the thread skips it
		uint64_t seq = 0;
		int id = 0;
		chem::Element element;
		std::shared_ptr<FragmentCore> core;
		Pose pose;
		std::vector<chem::SeedCell> seed;
		Vec3 center;
		float basis[9] = {};
	};

	void run();
	void apply(Op &o);
	void copy_props(const WorldProps &wp); // thread: into `sim`
	void mark_props(); // main thread: the sim's copy is stale, one handoff
	void fill_snapshot(uint64_t gen, const std::vector<chem::Zone> &zn, const Vec3 &focus, bool have_focus,
			std::chrono::steady_clock::time_point tick_deadline, std::chrono::steady_clock::time_point now, double period_s); // thread: into `scratch`

	std::unique_ptr<chem::SimSet> sim; // the thread's, between start() and stop()
	Snapshot scratch; // the thread's buffer; swapped with `published` once a tick
	std::thread thread;
	mutable std::mutex m;
	std::condition_variable cv;
	const Volume *vol = nullptr; // set by start(), read by the thread
	uint64_t gen = 0;
	float rate = 10.0f;
	float cell = 0.5f;
	bool quit = false;
	Snapshot published; // guarded by m
	std::vector<Op> ops; // guarded by m
	std::vector<chem::Zone> zones; // guarded by m: the zones the main thread last pushed
	WorldProps queued_props; // guarded by m
	bool props_dirty = false; // guarded by m
	bool fresh = false; // guarded by m
	int next_element = 1; // main thread only
	uint64_t next_op_seq = 0; // main thread only
	uint64_t applied_op_seq = 0; // chemistry thread only
	std::unordered_map<int, Pose> frag_poses; // guarded by m: latest value, written only when it changed
	Vec3 focus; // guarded by m
	bool have_focus = false; // guarded by m
	// Thread-only state for the 2 Hz cube cadence.
	bool cube_have = false;
	uint64_t cube_gen = 0;
	Vector3i cube_origin;
	int cube_side = 0;
	std::chrono::steady_clock::time_point cube_deadline{};
};

} // namespace dkv