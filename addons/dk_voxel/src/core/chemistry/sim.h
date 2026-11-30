// The simulation core: sparse per-cell field deviations, elements and zones. Godot-free (see selftest.cpp).
//
// Solid voxels (density >= 128) and water voxels hold state; a water cell has water_id's material and props.
// A cell is active while any field's |deviation| is at or above that field's epsilon, and a chunk with no
// active cells frees its storage. Rules only ever see the copied voxels of a tick, never the Volume.
#pragma once
#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/voxel_types.h"

#include <algorithm>
#include <bitset>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dkv {
class Volume;
}

namespace dkv::chem {

constexpr int CHUNK_CELLS = CHUNK * CHUNK * CHUNK;

// Integer lattice offset (squared length 3..6) closest in direction to `up`, or (0, 2, 0) if zero-length.
void nearest_up_cell(Vec3 up, int out[3]);

// A deviation handed to the next begin(): the caller's fragment or strike writes state into cells that may
// have no storage yet. A seed on air is ignored.
struct SeedCell {
	int x, y, z;
	float v[FIELD_COUNT];
};

// One 16^3 chunk of deviations, cell-major so Sim::Cell::v indexes the fields of one cell. `dv` accumulates
// one field's conduction before anything is applied, so a pass reads only old values.
struct ChemChunk {
	float v[CHUNK_CELLS][FIELD_COUNT];
	float dv[CHUNK_CELLS];
	std::vector<uint16_t> active;
	std::bitset<CHUNK_CELLS> is_active;
	uint32_t pass = 0; // the pass that took `pass_n`, so cells activated during it wait for the next one
	size_t pass_n = 0;
};

class Sim {
public:
	// `v` is null when the cell holds no state (its deviation reads as 0); rules call activate() before
	// writing one. `dv` is the accumulator of the field being conducted.
	struct Cell {
		int x, y, z;
		uint8_t material;
		float *v;
		float *dv;
		const MaterialProps &p;
	};

	explicit Sim(float cell);
	// Bounded flat-grid form over cells [0, size); outside is air, fields allocated on first activation.
	Sim(float cell, const int size[3]);

	MaterialProps props[256];
	World world;
	int up_cell[3] = {0, 2, 0}; // extra fire climb offset in this Sim's cell frame
	int water_id = -1; // the material set's liquid (Volume::water_id); -1 = none
	bool holds_state(Voxel v) const { return v.d >= 128 || (water_id >= 0 && has_liquid_bit(v)); }
	// A fragment's transitions are applied by the main thread a batch later: until the voxel actually goes,
	// the cell must not re-ignite or transition twice. Terrain applies its own changes before the next tick.
	bool defer_removal = false;
	bool is_removing(int x, int y, int z) const { return removing.count(key(x, y, z)) > 0; }
	uint8_t material_of(Voxel v) const { return water_id >= 0 && has_liquid_bit(v) ? (uint8_t)water_id : mat_of(v); } // chemistry material
	bool water_at(int x, int y, int z) const { return water_id >= 0 && has_liquid_bit(voxel_at(x, y, z)); }
	bool touches_water(int x, int y, int z) const; // the cell or one of its 6 neighbours is water

	// `id` > 0 inserts under the caller's id: the Godot side hands element ids out on the main thread, so
	// add_element() there can return before this thread applies the op. 0 = take the next id.
	int add_element(const Element &e, int id = 0);
	void move_element(int id, Vec3 center, const float basis[9]);
	void remove_element(int id);

	// One tick, in three phases. `begin` copies the voxels, drops air, applies the cap, seeds and elements;
	// `rules` runs the rule list; `end` settles and appends the transitions to `out`. `tick` is the three.
	// `extra` elements run for this tick only: they are not stored and need no id.
	void set_voxels(const std::vector<Voxel> &src, const int src_size[3]);
	void begin(const Volume &vol, const std::vector<Zone> &zones, const std::vector<Element> &extra, float dt);
	void begin(const std::vector<Zone> &zones, const std::vector<Element> &extra, float dt); // bounded, using set_voxels
	void rules(float dt);
	void end(std::vector<CellChange> &out);
	void tick(const Volume &vol, const std::vector<Zone> &zones, float dt, std::vector<CellChange> &out);

	// Deviations applied by the next begin().
	void seed(std::vector<SeedCell> cells);
	const std::unordered_map<int, Element> &all_elements() const { return elements; }
	// Local metres: a cell this returns true for counts as touching water. Null = none.
	std::function<bool(Vec3)> outside_water;

	// Visits every active cell inside a zone, chunk by chunk. This is one pass: a cell activated while it
	// runs is visited by the next pass, so a rule reads one consistent set of values.
	template <class F> void each_active(F &&f) {
		++pass;
		if (bounded) {
			if (!flat_fields || flat_fields->active.empty()) return;
			const size_t n = flat_fields->active.size();
			const int nx = size_[0], ny = size_[1];
			for (size_t i = 0; i < n; i++) {
				const int idx = flat_fields->active[i];
				const int x = idx % nx, y = (idx / nx) % ny, z = idx / (nx * ny);
				if (!in_zone(x, y, z)) continue;
				if (!skipped.empty() && skipped.count(key(x, y, z))) continue;
				const uint8_t m = material_of(flat_vox[idx]);
				Cell cell{x, y, z, m, &flat_fields->v[(size_t)idx * FIELD_COUNT], &flat_fields->dv[idx], props[m]};
				f(cell);
			}
			return;
		}
		// shortcut: a key vector per pass, a handful of allocations per tick; keep a member buffer if this gets hot.
		std::vector<ChunkKey> keys;
		keys.reserve(storage.size());
		for (const auto &kv : storage) keys.push_back(kv.first);
		for (const ChunkKey &k : keys) {
			auto it = storage.find(k); // a rule may have created chunks since the snapshot
			if (it == storage.end()) continue;
			const Sample *sm = sample(k);
			if (!sm) continue;
			ChemChunk &c = *it->second;
			if (c.pass != pass) {
				c.pass = pass;
				c.pass_n = c.active.size();
			}
			for (size_t i = 0; i < c.pass_n; i++) {
				const int idx = c.active[i];
				const int x = k.x * CHUNK + (idx & 15), y = k.y * CHUNK + ((idx >> 4) & 15), z = k.z * CHUNK + (idx >> 8);
				if (!in_zone(x, y, z)) continue;
				if (!skipped.empty() && skipped.count(key(x, y, z))) continue;
				const uint8_t m = material_of(sm->vox[idx]);
				Cell cell{x, y, z, m, &c.v[idx][0], &c.dv[idx], props[m]};
				f(cell);
			}
		}
	}

	// Visits every active cell as (x, y, z, v), in any order. No zone or cap filter: this is the stored
	// state, not what a rule would see.
	template <class F> void each_stored(F &&f) const {
		if (bounded) {
			if (!flat_fields) return;
			const int nx = size_[0], ny = size_[1];
			for (const int idx : flat_fields->active) {
				const int x = idx % nx, y = (idx / nx) % ny, z = idx / (nx * ny);
				f(x, y, z, &flat_fields->v[(size_t)idx * FIELD_COUNT]);
			}
			return;
		}
		for (const auto &kv : storage) {
			const ChemChunk &c = *kv.second;
			for (const int idx : c.active) {
				const int x = kv.first.x * CHUNK + (idx & 15), y = kv.first.y * CHUNK + ((idx >> 4) & 15), z = kv.first.z * CHUNK + (idx >> 8);
				f(x, y, z, c.v[idx]);
			}
		}
	}

	// Visits stored cells in the inclusive cell box [lo, hi], walking only the chunks it touches.
	template <class F> void each_stored_in(const int lo[3], const int hi[3], F &&f) const {
		if (lo[0] > hi[0] || lo[1] > hi[1] || lo[2] > hi[2]) return;
		if (bounded) {
			if (!flat_fields || flat_fields->active.empty()) return;
			const int x0 = std::max(0, lo[0]), x1 = std::min(size_[0] - 1, hi[0]);
			const int y0 = std::max(0, lo[1]), y1 = std::min(size_[1] - 1, hi[1]);
			const int z0 = std::max(0, lo[2]), z1 = std::min(size_[2] - 1, hi[2]);
			if (x0 > x1 || y0 > y1 || z0 > z1) return;
			const uint64_t bx = (uint64_t)(x1 - x0 + 1);
			const uint64_t by = (uint64_t)(y1 - y0 + 1);
			const uint64_t bz = (uint64_t)(z1 - z0 + 1);
			const size_t nact = flat_fields->active.size();
			const int nx = size_[0], ny = size_[1];
			if (bx <= nact && by <= nact / bx && bz <= nact / (bx * by)) {
				for (int z = z0; z <= z1; z++)
					for (int y = y0; y <= y1; y++)
						for (int x = x0; x <= x1; x++) {
							const size_t idx = flat_idx(x, y, z);
							if (flat_fields->is_active[idx]) f(x, y, z, &flat_fields->v[idx * FIELD_COUNT]);
						}
			} else {
				for (const int idx : flat_fields->active) {
					const int x = idx % nx, y = (idx / nx) % ny, z = idx / (nx * ny);
					if (x >= x0 && x <= x1 && y >= y0 && y <= y1 && z >= z0 && z <= z1)
						f(x, y, z, &flat_fields->v[(size_t)idx * FIELD_COUNT]);
				}
			}
			return;
		}
		if (storage.empty()) return;
		const int cx0 = floordiv(lo[0], CHUNK), cx1 = floordiv(hi[0], CHUNK);
		const int cy0 = floordiv(lo[1], CHUNK), cy1 = floordiv(hi[1], CHUNK);
		const int cz0 = floordiv(lo[2], CHUNK), cz1 = floordiv(hi[2], CHUNK);
		auto visit_chunk = [&](const ChunkKey &k, const ChemChunk &c) {
			const int bx = k.x * CHUNK, by = k.y * CHUNK, bz = k.z * CHUNK;
			for (const int idx : c.active) {
				const int x = bx + (idx & 15), y = by + ((idx >> 4) & 15), z = bz + (idx >> 8);
				if (x >= lo[0] && x <= hi[0] && y >= lo[1] && y <= hi[1] && z >= lo[2] && z <= hi[2])
					f(x, y, z, c.v[idx]);
			}
		};
		const uint64_t nx = (uint64_t)(int64_t(cx1) - cx0 + 1);
		const uint64_t ny = (uint64_t)(int64_t(cy1) - cy0 + 1);
		const uint64_t nz = (uint64_t)(int64_t(cz1) - cz0 + 1);
		if (nx <= storage.size() && ny <= storage.size() / nx && nz <= storage.size() / (nx * ny)) {
			for (int cz = cz0; cz <= cz1; cz++)
				for (int cy = cy0; cy <= cy1; cy++)
					for (int cx = cx0; cx <= cx1; cx++) {
						const ChunkKey k(cx, cy, cz);
						auto it = storage.find(k);
						if (it != storage.end()) visit_chunk(k, *it->second);
					}
		} else {
			for (const auto &kv : storage) {
				const ChunkKey &k = kv.first;
				if (k.x < cx0 || k.x > cx1 || k.y < cy0 || k.y > cy1 || k.z < cz0 || k.z > cz1) continue;
				visit_chunk(k, *kv.second);
			}
		}
	}

	float absolute(const Cell &c, FieldId f) const;
	void set_absolute(Cell &c, FieldId f, float a);
	// Null when dry air or the chunk was not copied this tick. The returned Cell is valid until the next call.
	Cell *neighbor(const Cell &c, int dx, int dy, int dz);
	void activate(int x, int y, int z); // marks a cell that holds state active, creating its storage
	void transition(const Cell &c, int16_t to, bool exploded = false);
	float field(int x, int y, int z, FieldId f) const; // deviation, 0 if no storage (tests, snapshot)
	// Pointer to active cell's field deviations, or nullptr when at rest.
	const float *stored(int x, int y, int z) const {
		if (bounded) {
			if (!flat_fields || !in_grid(x, y, z)) return nullptr;
			const size_t idx = flat_idx(x, y, z);
			return flat_fields->is_active[idx] ? &flat_fields->v[idx * FIELD_COUNT] : nullptr;
		}
		auto it = storage.find(ChunkKey(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK)));
		if (it == storage.end()) return nullptr;
		const int idx = local(x, y, z);
		return it->second->is_active.test(idx) ? it->second->v[idx] : nullptr;
	}
	// The same cell for writing, as a rule would see it this tick: null outside every zone, over the cap, or when its
	// chunk was not copied.
	float *writable(int x, int y, int z) {
		if (!in_zone(x, y, z) || (!skipped.empty() && skipped.count(key(x, y, z)))) return nullptr;
		if (!bounded && !sample(ChunkKey(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK)))) return nullptr;
		return const_cast<float *>(stored(x, y, z));
	}
	const Voxel *flat_voxels() const { return flat_vox.data(); }
	const int *grid_size() const { return size_; }
	size_t grid_cells() const { return total_; }
	Voxel voxel(int x, int y, int z) const { return voxel_at(x, y, z); }
	size_t chunk_count() const;
	size_t active_count() const;
	size_t bytes() const;
	// Visits every cell of a side^3 cell cube whose min corner is `lo`, in any order: its voxel and its
	// deviations (null when the cell has no state). Reads the Volume chunk by chunk, so the chemistry thread
	// can fill the snapshot texture outside a tick. Godot-free: the caller owns the encoding.
	// `Vol` is a Volume: a template parameter so this header need not include voxel_volume.h.
	template <class Vol, class F> void each_cell(const Vol &vol, const int lo[3], int side, F &&f) const {
		std::vector<Voxel> vox(CHUNK_CELLS);
		const int hi[3] = {lo[0] + side, lo[1] + side, lo[2] + side};
		for (int cz = floordiv(lo[2], CHUNK); cz * CHUNK < hi[2]; cz++)
			for (int cy = floordiv(lo[1], CHUNK); cy * CHUNK < hi[1]; cy++)
				for (int cx = floordiv(lo[0], CHUNK); cx * CHUNK < hi[0]; cx++) {
					const bool has = vol.copy_chunk(cx, cy, cz, vox.data());
					const ChemChunk *c = nullptr;
					if (!bounded) {
						auto it = storage.find(ChunkKey(cx, cy, cz));
						c = it == storage.end() ? nullptr : it->second.get();
					}
					const int z0 = std::max(lo[2], cz * CHUNK), z1 = std::min(hi[2], (cz + 1) * CHUNK);
					const int y0 = std::max(lo[1], cy * CHUNK), y1 = std::min(hi[1], (cy + 1) * CHUNK);
					const int x0 = std::max(lo[0], cx * CHUNK), x1 = std::min(hi[0], (cx + 1) * CHUNK);
					for (int z = z0; z < z1; z++)
						for (int y = y0; y < y1; y++)
							for (int x = x0; x < x1; x++) {
								const int idx = local(x, y, z);
								const float *dev = nullptr;
								if (bounded) {
									if (flat_fields && in_grid(x, y, z)) {
										const size_t fi = flat_idx(x, y, z);
										if (flat_fields->is_active[fi]) dev = &flat_fields->v[fi * FIELD_COUNT];
									}
								} else if (c && c->is_active.test(idx)) {
									dev = c->v[idx];
								}
								f(x, y, z, has ? vox[idx] : Voxel{}, dev);
							}
				}
	}
	// Rules that hand a neighbour state must test this first: the front stops at the chemistry distance, so
	// a cell outside every zone is never visited again and would keep whatever it was given.
	bool in_zone(int x, int y, int z) const;

private:
	struct Sample {
		Voxel vox[CHUNK_CELLS];
		uint32_t tick = 0;
	};

	struct FlatFields {
		std::unique_ptr<float[]> v;
		std::unique_ptr<float[]> dv;
		std::unique_ptr<uint8_t[]> is_active;
		std::vector<int> active;
	};

	void finish_begin(const Volume *vol, float dt, const std::vector<Element> &extra);
	void copy_voxels(const Volume &vol, const std::vector<Element> &extra); // every stored chunk + its face neighbours, once each
	void element_bounds(const Element &e, int lo[3], int hi[3]) const; // cell box the element can write
	void drop_air();
	void clear_landed(); // forgets queued transitions whose change the caller has applied
	void cap_cells();
	void apply_seeds();
	void step_elements(const Volume *vol, float dt, const std::vector<Element> &extra);
	void write_element(const Volume *vol, const Element &e, float dt);
	bool point_in_zone(Vec3 p) const;
	void settle(); // deactivates cells at rest, frees chunks with none

	const Sample *sample(const ChunkKey &k) const;
	Voxel voxel_at(int x, int y, int z) const;
	Cell *cell_at(int x, int y, int z); // null when the voxel holds no state (dry air, or its chunk was not copied)
	static int local(int x, int y, int z) { return (x & 15) | ((y & 15) << 4) | ((z & 15) << 8); }
	static uint64_t key(int x, int y, int z);
	bool in_grid(int x, int y, int z) const {
		return (unsigned)x < (unsigned)size_[0] && (unsigned)y < (unsigned)size_[1] && (unsigned)z < (unsigned)size_[2];
	}
	size_t flat_idx(int x, int y, int z) const {
		return (size_t)x + (size_t)size_[0] * ((size_t)y + (size_t)size_[1] * (size_t)z);
	}

	const float cell;
	const bool bounded = false;
	int size_[3] = {0, 0, 0};
	size_t total_ = 0;
	std::vector<Voxel> flat_vox;
	std::unique_ptr<FlatFields> flat_fields;
	std::unordered_map<ChunkKey, std::unique_ptr<ChemChunk>, ChunkKeyHash> storage;
	std::unordered_map<ChunkKey, std::unique_ptr<Sample>, ChunkKeyHash> samples;
	std::unordered_map<int, Element> elements;
	std::vector<SeedCell> seeds; // applied by the next begin()
	std::unordered_map<uint64_t, int16_t> removing; // cell -> the material its queued transition lands on
	std::unordered_set<uint64_t> skipped; // over world.cell_cap: the cells farthest from every zone
	std::vector<CellChange> pending;
	std::optional<Cell> nb; // the one Cell neighbor() and cell_at() hand out
	const std::vector<Zone> *zones = nullptr;
	uint32_t now = 0;
	uint32_t pass = 0;
	int next_element = 1;
};

} // namespace dkv::chem
