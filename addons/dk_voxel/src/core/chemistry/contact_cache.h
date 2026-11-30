// Persistent contact lists between touching bodies and spatial grid broadphase. Godot-free (see selftest.cpp).
#pragma once
#include "core/chemistry/chem.h"
#include "core/fragment_core.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dkv {
class Volume;
}

namespace dkv::chem {

struct ContactEntry {
	int a[3];
	int b[3];
	uint8_t probe; // bit 0: A's cell probed, bit 1: B's
	uint8_t mat_a = 0, mat_b = 0; // the two cells' materials when the list was built
};

struct Aabb {
	Vec3 lo;
	Vec3 hi;
};

// Largest corner displacement in metres among the 8 corners of [lo, hi] from `built` to `now`.
float pair_drift(const Pose &built, const Pose &now, Vec3 lo, Vec3 hi);

// Per-tick cache of terrain chunks copied once via Volume::copy_chunk, avoiding per-voxel locks.
struct TerrainChunkCache {
	struct Entry {
		Voxel vox[CHUNK * CHUNK * CHUNK];
		uint64_t tick = 0;
		uint64_t stamp = 0; // Volume::chunk_stamp of the copy
		bool has = false;
		int lo[3], hi[3]; // the solid cells' box, chunk-local; lo > hi when there are none
	};
	const Volume *vol = nullptr;
	uint64_t tick = 0;
	std::unordered_map<ChunkKey, std::unique_ptr<Entry>, ChunkKeyHash> chunks;

	void begin_tick(const Volume &v);
	Entry &chunk(const ChunkKey &k); // this tick's copy; recopied only when the chunk changed
	Voxel get(int x, int y, int z);
	bool solid_in(const int lo[3], const int hi[3]); // any solid cell may lie in the inclusive cell box
};

// Descriptor for one side of a contact pair passed to ContactCache::list().
struct ContactBody {
	using PrepareFn = bool (*)(void *ctx, const Voxel *&vox, int size[3]);

	int id = 0;
	bool is_terrain = false;
	const Voxel *vox = nullptr;
	int size[3] = {0, 0, 0};
	PrepareFn prepare = nullptr;
	void *ctx = nullptr;
	TerrainChunkCache *terrain = nullptr;
	Pose vp;
	Vec3 world_lo, world_hi; // fragment: solid AABB grown by 1 cell; terrain: loaded chunks AABB
	Vec3 local_lo, local_hi; // solid bounds in `vp` frame (metres), for pair_drift
	uint64_t version = 0;
	float cell = 0.5f;
};

class ContactCache {
public:
	static constexpr uint64_t UNUSED_TTL = 100;

	void begin_tick();
	// The cached list when it is still valid, else null.
	const std::vector<ContactEntry> *find(const ContactBody &a, const ContactBody &b);
	const std::vector<ContactEntry> &list(const ContactBody &a, const ContactBody &b);
	void drop(int body);
	size_t builds() const { return builds_; }
	size_t size() const { return records_.size(); }

private:
	struct PairId {
		int a = 0;
		int b = 0;
		bool a_terrain = false;
		bool operator==(const PairId &o) const { return a == o.a && b == o.b && a_terrain == o.a_terrain; }
	};
	struct PairIdHash {
		size_t operator()(const PairId &k) const {
			uint64_t h = (uint32_t)k.a * 0x9e3779b97f4a7c15ull ^ (uint32_t)k.b * 0xc2b2ae3d27d4eb4full ^ (k.a_terrain ? 1ull : 0ull);
			h ^= h >> 29;
			h *= 0xbf58476d1ce4e5b9ull;
			h ^= h >> 32;
			return (size_t)h;
		}
	};
	struct ChunkStamp {
		ChunkKey key;
		uint64_t stamp = 0;
	};
	struct Record {
		std::vector<ContactEntry> entries;
		Pose rel_built;
		Vec3 drift_lo, drift_hi;
		uint64_t ver_a = 0;
		uint64_t ver_b = 0;
		std::vector<ChunkStamp> terrain_stamps;
		uint64_t last_used = 0;
	};

	std::unordered_map<PairId, Record, PairIdHash> records_;
	uint64_t tick_ = 0;
	size_t builds_ = 0;
};

class BoxGrid {
public:
	std::vector<std::pair<int, int>> pairs(const std::vector<Aabb> &boxes);

private:
	struct CellBox {
		int cx0 = 0, cy0 = 0, cz0 = 0;
		int cx1 = 0, cy1 = 0, cz1 = 0;
		bool valid = false;
		bool in_grid = false;
	};
	std::vector<CellBox> cell_boxes_;
	std::vector<int> head_;
	std::vector<int> next_;
	std::vector<int> item_;
	std::vector<uint32_t> stamp_;
	std::vector<int> oversized_;
	uint32_t cur_stamp_ = 0;
};

} // namespace dkv::chem
