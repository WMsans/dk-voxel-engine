// A sampled signed-distance grid, and the voxelizer that turns a triangle mesh into one. The level parts
// (terrain/level_terrain.h) are these grids made offline; VoxelWorld::build_mesh makes one at load time and
// pastes it as an edit. Godot-free.
#pragma once
#include "voxel_types.h"

#include <vector>

namespace dkv {

struct SdfGrid {
	static constexpr float SD_SCALE = 16.0f; // stored value = signed distance in cells * SD_SCALE
	float origin[3] = {0, 0, 0}, cell = 1.0f; // position of sample (0,0,0), spacing; metres
	int n[3] = {0, 0, 0}; // samples per axis, each >= 2
	std::vector<int8_t> sd; // x fastest, then y, then z; negative inside, clamped to +-127
	std::vector<uint8_t> mat; // optional, one per sample: what a BUILD paints instead of its single material
	float sample(Vec3 p) const; // trilinear, metres; outside the grid = as far as the grid stores
	uint8_t material_at(Vec3 p, uint8_t fallback) const; // of the most solid surrounding sample
};

// A rough ball for tearing terrain off: radius varies by up to 22 % with `seed`. Samples sit on multiples of `cell`.
SdfGrid lumpy_ball(Vec3 center, float radius, float cell, uint32_t seed);
// `src` moved rigidly and resampled onto the multiples of its cell: a source point q lands at
// to + basis * (q - pivot). `basis` is row-major, as in Volume::edit.
SdfGrid moved_grid(const SdfGrid &src, Vec3 pivot, const float basis[9], Vec3 to);
// Solid volume in m^3. Fills its centre of mass and, when given, m^3 per material (256 entries).
float grid_solid(const SdfGrid &g, Vec3 &center, float *per_material = nullptr);

// `tris` = 3 corners per triangle, metres. The mesh may be several closed shells that overlap (a canopy of
// leaf clusters): a point is inside when at least two of three axis rays see a non-zero winding number.
// Samples sit on the multiples of `cell`, so a grid made at a volume's cell size lines up with its voxels.
// Distances are exact within 2 cells of the surface, which is all the density band needs.
SdfGrid voxelize_triangles(const std::vector<Vec3> &tris, float cell);

} // namespace dkv
