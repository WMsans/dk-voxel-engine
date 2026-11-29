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

	// A whole body (a torn fragment): one state for the piece, exchanging with the cells (solid or water)
	// inside its sphere. `v` is absolute, like an element's target.
	struct Body {
		uint8_t material;
		Vec3 center;
		float radius;
		float v[FIELD_COUNT];
		bool burned_out = false;
	};

	MaterialProps props[256];
	World world;
	int water_id = -1; // the material set's liquid (Volume::water_id); -1 = none
	bool holds_state(Voxel v) const { return v.d >= 128 || (water_id >= 0 && has_liquid_bit(v)); }
	uint8_t material_of(Voxel v) const { return water_id >= 0 && has_liquid_bit(v) ? (uint8_t)water_id : mat_of(v); } // chemistry material
	bool water_at(int x, int y, int z) const { return water_id >= 0 && has_liquid_bit(voxel_at(x, y, z)); }
	bool touches_water(int x, int y, int z) const; // the cell or one of its 6 neighbours is water

	// `id` > 0 inserts under the caller's id: the Godot side hands element ids out on the main thread, so
	// add_element() there can return before this thread applies the op. 0 = take the next id.
	int add_element(const Element &e, int id = 0);
	void move_element(int id, Vec3 center, const float basis[9]);
	void remove_element(int id);

	int add_body(uint8_t material, Vec3 center, float radius, const float init[FIELD_COUNT], int id = 0);
	void move_body(int id, Vec3 center);
	void remove_body(int id);
	const Body *body(int id) const;
	const std::unordered_map<int, Body> &all_bodies() const { return bodies; }
	std::vector<int> take_burned_out();

	// One tick, in three phases. `begin` copies the voxels, drops air, applies the cap, seeds and elements;
	// `rules` runs the rule list; `end` settles and appends the transitions to `out`. `tick` is the three.
	// `extra` elements run for this tick only: they are not stored and need no id.
	void begin(const Volume &vol, const std::vector<Zone> &zones, const std::vector<Element> &extra, float dt);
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
		for (const auto &kv : storage) {
			const ChemChunk &c = *kv.second;
			for (const int idx : c.active) {
				const int x = kv.first.x * CHUNK + (idx & 15), y = kv.first.y * CHUNK + ((idx >> 4) & 15), z = kv.first.z * CHUNK + (idx >> 8);
				f(x, y, z, c.v[idx]);
			}
		}
	}

	float absolute(const Cell &c, FieldId f) const;
	void set_absolute(Cell &c, FieldId f, float a);
	// Null when dry air or the chunk was not copied this tick. The returned Cell is valid until the next call.
	Cell *neighbor(const Cell &c, int dx, int dy, int dz);
	void activate(int x, int y, int z); // marks a cell that holds state active, creating its storage
	void transition(const Cell &c, int16_t to);
	float field(int x, int y, int z, FieldId f) const; // deviation, 0 if no storage (tests, snapshot)
	size_t chunk_count() const;
	size_t active_count() const;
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
					auto it = storage.find(ChunkKey(cx, cy, cz));
					const ChemChunk *c = it == storage.end() ? nullptr : it->second.get();
					const int z0 = std::max(lo[2], cz * CHUNK), z1 = std::min(hi[2], (cz + 1) * CHUNK);
					const int y0 = std::max(lo[1], cy * CHUNK), y1 = std::min(hi[1], (cy + 1) * CHUNK);
					const int x0 = std::max(lo[0], cx * CHUNK), x1 = std::min(hi[0], (cx + 1) * CHUNK);
					for (int z = z0; z < z1; z++)
						for (int y = y0; y < y1; y++)
							for (int x = x0; x < x1; x++) {
								const int idx = local(x, y, z);
								const float *dev = (c && c->is_active.test(idx)) ? c->v[idx] : nullptr;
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

	void copy_voxels(const Volume &vol, const std::vector<Element> &extra); // every stored chunk + its face neighbours, once each
	void element_bounds(const Element &e, int lo[3], int hi[3]) const; // cell box the element can write
	void drop_air();
	void cap_cells();
	void apply_seeds();
	void step_elements(float dt, const std::vector<Element> &extra);
	void write_element(const Element &e, float dt);
	void step_bodies(float dt);
	bool point_in_zone(Vec3 p) const;
	void settle(); // deactivates cells at rest, frees chunks with none

	const Sample *sample(const ChunkKey &k) const;
	Voxel voxel_at(int x, int y, int z) const;
	Cell *cell_at(int x, int y, int z); // null when the voxel holds no state (dry air, or its chunk was not copied)
	static int local(int x, int y, int z) { return (x & 15) | ((y & 15) << 4) | ((z & 15) << 8); }
	static uint64_t key(int x, int y, int z);

	const float cell;
	std::unordered_map<ChunkKey, std::unique_ptr<ChemChunk>, ChunkKeyHash> storage;
	std::unordered_map<ChunkKey, std::unique_ptr<Sample>, ChunkKeyHash> samples;
	std::unordered_map<int, Element> elements;
	std::vector<SeedCell> seeds; // applied by the next begin()
	std::unordered_map<int, Body> bodies;
	std::vector<int> burned; // ids marked burned_out, removed by take_burned_out()
	std::unordered_set<uint64_t> skipped; // over world.cell_cap: the cells farthest from every zone
	std::vector<CellChange> pending;
	std::optional<Cell> nb; // the one Cell neighbor() and cell_at() hand out
	const std::vector<Zone> *zones = nullptr;
	uint32_t now = 0;
	uint32_t pass = 0;
	int next_element = 1;
	int next_body = 1;
};

} // namespace dkv::chem
