// Chunk storage, edits, queries and per-chunk serialisation. Godot-free (see selftest.cpp).
#pragma once
#include "core/chemistry/chem.h"
#include "sdf_grid.h"
#include "voxel_generator.h"

#include <memory>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace dkv {

class Volume {
public:
	explicit Volume(float cell_size); // endless: no chunk bounds, starts empty
	Volume(int chunks_x, int chunks_y, int chunks_z, float cell_size); // bounded [0, n) in chunks, all air

	~Volume();

	const float cell;
	const bool bounded;
	const int bmin[3], bmax[3]; // chunk bounds, exclusive max; unused when endless
	float lod_error[3] = {0.0f, 0.02f, 0.12f}; // QEF error budget per LOD (cells^2)
	uint8_t hardness[256] = {}; // erase needs power >= hardness
	int water_id = -1; // the material set's liquid; -1 = none, and the liquid bit means nothing
	bool is_water(Voxel v) const { return water_id >= 0 && has_liquid_bit(v); }
	// Bananza's InnerMaterial: an erase rewrites every voxel it carves into to inner[m], so a dug surface shows
	// its broken inside (grass -> torn turf, rock -> broken rock). Identity = no change. Chains (a -> b -> c)
	// advance one step per dig over the same voxels.
	uint8_t inner[256];
	bool expose_inner = true; // false while authoring (ruins, level dressing): carve without the broken look

	bool in_bounds(int cx, int cy, int cz) const; // always true when endless
	bool has_chunk(int cx, int cy, int cz) const;
	uint64_t chunk_stamp(int cx, int cy, int cz) const; // 0 when missing; grows on fill, edit, apply_cells, removal
	bool neighbors_ready(int cx, int cy, int cz) const; // chunk + 26 neighbours present, or outside bounds
	std::vector<ChunkKey> loaded_chunks() const;
	std::vector<ChunkKey> water_chunks() const; // chunks holding at least one water voxel; empty when water_id < 0
	size_t chunk_count() const;

	// Serialise one chunk: u8 format = 1, then per block u8 kind (0 uniform, 1 dense, 2 dense + Hermite)
	// and the uniform voxel (2 bytes) or 1024 voxel bytes or 1024 + 512*9 Hermite bytes. Empty if missing.
	std::vector<uint8_t> serialize_chunk(int cx, int cy, int cz) const;
	bool deserialize_chunk(int cx, int cy, int cz, const uint8_t *data, size_t size); // false on bad data
	void remove_chunks(const std::vector<ChunkKey> &keys); // one lock for all: a writer waits for every meshing worker
	bool is_modified(int cx, int cy, int cz) const;
	void clear_modified(int cx, int cy, int cz);

	// Fill (or replace) one chunk: g == nullptr = air. Thread-safe: generates without the lock, inserts
	// under the unique lock.
	void fill_chunk(int cx, int cy, int cz, const Generator *g);
	// Fill (or replace) every chunk in the bounds on `threads` threads. Endless volumes have no bounds.
	void fill_all(const Generator *g, int threads);

	// center/half in world units; basis = 3x3 rotation, shape-local axes in columns. half.x = radius for
	// SPHERE and CYLINDER (half.y = cylinder half height). strength scales SMOOTH. sharp writes Hermite data.
	// MESH reads `grid` in volume coordinates and ignores the basis; center/half = the grid's box.
	EditResult edit(Shape s, Mode m, Vec3 center, Vec3 half, const float basis[9], uint8_t material, int power, float strength, bool sharp, const SdfGrid *grid = nullptr);
	// Applies chemistry transitions as one batch: a material swap, or removal (density to air). A water voxel
	// matches `from == water_id`: a solid `to` fills it ({255, to}), REMOVE drains it. A solid whose `to` is the
	// water id empties to water ({0, LIQUID_BIT | its material}). A cell whose material or solidity no longer
	// matches `from` is skipped, so a dig or build the transition raced never gets undone. Hermite edges
	// touching a voxel whose density changed are cleared, as edit() does for a non-sharp write.
	EditResult apply_cells(const std::vector<chem::CellChange> &changes);
	// What an ERASE with `shape` at `power` would take, as a grid with materials. Changes nothing. Voxels
	// within 2 cells of the cut take their inner material, like the wall the erase leaves behind.
	SdfGrid capture(const SdfGrid &shape, int power) const;

	// Thread-safe against edit(). Returns false (and leaves out empty) when the chunk has no surface, terrain or water.
	bool mesh_chunk(int x, int y, int z, int lod, MeshData &out) const;

	Vec3 chunk_origin(int cx, int cy, int cz) const; // metres: (c * CHUNK) * cell
	// hit_liquid: also stops at the first sample whose nearest voxel is water (pos there, material water_id).
	RayHit raycast(Vec3 origin, Vec3 dir, float max_dist, bool hit_liquid = false) const; // locks mtx for the whole march
	bool in_liquid(Vec3 p) const; // nearest voxel is water
	float liquid_level(Vec3 p) const; // NaN unless in_liquid; else the top water voxel's centre y above p's column
	float density(Vec3 p) const; // trilinear, 0..255, locks mtx
	Voxel get(int x, int y, int z) const; // missing chunk or outside bounds = air, locked against fill_chunk
	// Copy one chunk's voxels out, index x + 16 * (y + 16 * z): one shared lock, false if the chunk is missing.
	bool copy_chunk(int cx, int cy, int cz, Voxel out[CHUNK * CHUNK * CHUNK]) const;

private:
	struct Chunk; // defined in voxel_volume.cpp
	std::unordered_map<ChunkKey, std::unique_ptr<Chunk>, ChunkKeyHash> chunks;
	uint64_t next_stamp_ = 0; // monotonic per-volume stamp counter, mutated under mtx
	mutable std::shared_mutex mtx; // ponytail: one global lock; per-chunk locks if workers contend.

	// The unlocked queries: the caller holds mtx (shared or unique), so a traversal of many voxels
	// locks once instead of per voxel. Workers insert under the unique lock, so nothing may read the
	// chunk map without it.
	Voxel get_unlocked(int x, int y, int z) const;
	float density_unlocked(Vec3 p) const;
	RayHit raycast_unlocked(Vec3 origin, Vec3 dir, float max_dist, bool hit_liquid) const;
	bool water_at_unlocked(Vec3 p) const;

	// Callers must hold mtx. Null when the chunk is missing.
	Chunk *chunk_at(int cx, int cy, int cz);
	const Chunk *chunk_at(int cx, int cy, int cz) const;
	// The closed-world rule: on a bounded volume the outer half-voxel reads as air, so the surface closes
	// on every side. Always true when endless.
	bool in_world(int x, int y, int z) const;
	// Resolves a block: null when its chunk is missing, and uniform is a uniform block's value.
	const Block *block_at(int bx, int by, int bz, Voxel &uniform) const;
	Voxel *writable(int x, int y, int z, Chunk **chunk_out = nullptr);
	uint8_t *hermite_at(int x, int y, int z, bool create);
	static int vidx(int x, int y, int z) { return (z & 7) << 6 | (y & 7) << 3 | (x & 7); }
	// The water surface of one chunk, appended to out.wpos/wnrm/widx: surface nets over mesh_chunk's copied
	// samples (D, M raw with the liquid bit, samples -MESH_PAD..CHUNK+MESH_PAD-1). voxel_water_mesher.cpp.
	void mesh_water(const uint8_t *D, const uint8_t *M, MeshData &out) const;
};

// Meshes a grid on its own, closed on every side, with positions relative to `pivot`.
MeshData mesh_grid(const SdfGrid &g, Vec3 pivot);
} // namespace dkv
