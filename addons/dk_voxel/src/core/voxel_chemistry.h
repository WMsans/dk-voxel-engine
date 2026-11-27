// The Godot side of chemistry: the Sim on its own thread, the element op queue, and the snapshot the main
// thread reads. The sim never touches a RID or a Variant; the main thread never waits on a tick except where it
// says so (reset, free and predelete join the thread before the Volume goes).
#pragma once
#include "voxel_volume.h"

#include <godot_cpp/variant/vector3.hpp>
#include <godot_cpp/variant/vector3i.hpp>

#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace godot;

namespace dkv {

// The one RGBA8 encoding. Task 8's texture and shader and Task 7's get_chem_color read these same bytes:
// R temperature over -64..956 C, G wetness, B fire (0 = not burning, else at least 1), A charge.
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

// One whole chemical body as a snapshot carries it: absolute field values, so a fragment needs no rest handling
// of its own. `burning` is its own reaction progress, not the fire strength the cells around it hold.
struct BodyOut {
	int id = 0;
	float v[chem::FIELD_COUNT] = {};
	bool burning = false;
};

struct ChemState {
	// Everything the sim copies from the world: the material set's chemistry table and the world's ambient and
	// charge speed. One struct, so a change is one handoff.
	struct WorldProps {
		chem::MaterialProps props[256];
		float ambient = 20.0f;
		float charge_speed = 8.0f;
		int water_id = -1; // Volume::water_id
	};

	// One tick's outputs: transitions, the shader's cube and the queries' samples. Handed over by swap, so
	// neither thread waits on the other.
	struct Snapshot {
		uint64_t gen = 0; // the world generation that produced it; another generation's data is dropped
		std::vector<chem::CellChange> changes;
		std::vector<uint8_t> tex; // RGBA8, tex_side^3 * 4 bytes, x fastest
		Vector3i tex_origin; // the cell coordinate (not metres) of tex[0]
		int tex_side = 0;
		uint64_t tex_hash = 0; // FNV-1a of `tex`, so an unchanged snapshot is not re-uploaded
		std::vector<Vector3> burning; // volume space, cell centres
		std::vector<BodyOut> bodies;
		std::vector<int> burned_out;
	};

	ChemState();
	~ChemState();

	// Main thread. start() joins any running thread first and builds a fresh Sim, so a reset never carries
	// state across. stop() is idempotent.
	void start(const Volume &vol, uint64_t gen);
	void stop();
	void set_rate(float hz); // clamped to 0.1..60 Hz: a higher rate busy-loops the tick, cube hash and upload
	void set_zones(const std::vector<chem::Zone> &zones);
	void set_material_props(const chem::MaterialProps table[256]); // copies into `props` and queues the update
	void set_ambient(float v);
	void set_charge_speed(float v);

	int add_element(const chem::Element &e); // hands the id out here, so the call returns at once
	void move_element(int id, const Vec3 &center, const float basis[9]);
	void remove_element(int id);

	int add_body(uint8_t material, const Vec3 &center, float radius, const float init[chem::FIELD_COUNT]);
	void move_body(int id, const Vec3 &center);
	void remove_body(int id);

	// Takes the newest snapshot into `latest`; false when there is none or it belongs to another generation.
	bool take(uint64_t gen);

	float get_rate() const { return rate; }
	WorldProps props; // main-thread copy: get_chemistry's rest values, and what start() hands the new Sim
	Snapshot latest; // main thread only: the last accepted snapshot (texture, burning points, bodies)
	std::vector<chem::CellChange> pending; // transitions waiting for the next apply
	std::vector<chem::CellChange> gathered; // transitions from snapshots, moved into `pending` every 0.25 s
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

private:
	struct Op {
		enum Kind : uint8_t { ADD_ELEMENT, MOVE_ELEMENT, REMOVE_ELEMENT, ADD_BODY, MOVE_BODY, REMOVE_BODY } kind = ADD_ELEMENT;
		uint64_t gen = 0; // queued for a generation that a reset() dropped: the thread skips it
		int id = 0;
		chem::Element element;
		uint8_t material = 0;
		float radius = 0.0f;
		float init[chem::FIELD_COUNT] = {};
		Vec3 center;
		float basis[9] = {};
	};

	void run();
	void apply(const Op &o);
	void copy_props(const WorldProps &wp); // thread: into `sim`
	void mark_props(); // main thread: the sim's copy is stale, one handoff
	void fill_snapshot(uint64_t gen, const std::vector<chem::Zone> &zones); // thread: into `scratch`

	std::unique_ptr<chem::Sim> sim; // the thread's, between start() and stop()
	Snapshot scratch; // the thread's buffer; swapped with `published` once a tick
	std::thread thread;
	std::mutex m;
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
	int next_body = 1; // main thread only
};

} // namespace dkv
