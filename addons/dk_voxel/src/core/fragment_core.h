// A torn voxel fragment: a bounded Volume in its own local frame, plus what the live-fragment sim asks of it
// (dig, split, boxes, contact). Godot-free, like the rest of core/ (see selftest.cpp).
#pragma once
#include "voxel_volume.h"

#include <array>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace dkv {

// A rigid pose: common space = t + basis * local, basis row-major as in Volume::edit.
struct Pose {
	Vec3 t;
	float b[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
	Vec3 to(Vec3 local) const { return t + Vec3(local.x * b[0] + local.y * b[1] + local.z * b[2], local.x * b[3] + local.y * b[4] + local.z * b[5], local.x * b[6] + local.y * b[7] + local.z * b[8]); }
	Vec3 from(Vec3 p) const { const Vec3 d = p - t; return Vec3(d.x * b[0] + d.y * b[3] + d.z * b[6], d.x * b[1] + d.y * b[4] + d.z * b[7], d.x * b[2] + d.y * b[5] + d.z * b[8]); }
};

// The solid cells of one material, 6-connected to (x, y, z) and within `radius` cells of it: what shatters as one.
std::vector<std::array<int, 3>> connected_cells(const Volume &v, int x, int y, int z, float radius);
// The solid cell nearest a point of the volume whose material `want` accepts, within 2 cells. False: none.
bool nearest_cell(const Volume &v, Vec3 p, const bool want[256], int out[3]);

struct LocalBox { Vec3 min, max; }; // metres, local frame

class FragmentCore {
public:
	// The chunk count must cover the samples plus the 1-voxel air border a bounded volume keeps; make() is the
	// way in.
	FragmentCore(int chunks_x, int chunks_y, int chunks_z, float cell);

	Volume vol; // bounded, water_id = -1
	Vec3 origin; // local position of sample (0,0,0); local 0 = the mesh origin, make()'s pivot

	struct Bounds {
		int lo[3], hi[3];
		// Bumped by every rebuild: SimSet caches the world AABB keyed on it, so a dig invalidates that cache.
		uint64_t version = 0;
	}; // inclusive solid sample bounds; lo > hi when empty
	// Mutex-guarded copy: dig()/split() write it on the main thread, SimSet reads it on its own.
	Bounds bounds() const;

	static std::shared_ptr<FragmentCore> make(const SdfGrid &g, Vec3 pivot, const Volume &rules);
	void copy_rules(const Volume &v); // hardness, inner, expose_inner
	Vec3 sample_pos(int x, int y, int z) const;
	EditResult dig(Shape s, Vec3 local_center, Vec3 half, const float basis[9], int power, bool sharp);
	EditResult apply(const std::vector<chem::CellChange> &changes);
	// Reads bounds().version before copying voxels [0, size), so a racing write is copied again next tick.
	uint64_t copy(std::vector<Voxel> &out, int size[3]) const;

	struct Split {
		std::vector<std::shared_ptr<FragmentCore>> pieces;
		std::vector<std::array<int, 3>> offsets; // piece sample (0,0,0) in this fragment's samples
		std::array<float, 256> slivers{}; // m^3 per material: components under 8 cells
		// m^3 per material of the slivers past the 256-component cap: the parent lost them, no sliver entry.
		std::array<float, 256> removed{};
	};
	Split split(); // piece sample + offset = this fragment's sample

	float solid(Vec3 &center, float *per_material) const; // m^3, local centre of mass
	int solid_cells() const; // samples with d >= 128
	SdfGrid grid() const; // local frame, for merge
	// A flat copy of every sample, index x + nx * (y + ny * z); a fragment volume starts at chunk 0.
	void samples(std::vector<Voxel> &out, int &nx, int &ny) const;
	MeshData mesh() const; // local frame, LOD 0
	std::vector<LocalBox> boxes() const;
	bool contact(const Pose &self, int x, int y, int z, const Volume &other, const Pose &op, int out[3]) const;
	static bool touch(const FragmentCore &a, const Pose &pa, const FragmentCore &b, const Pose &pb);
	static bool touch_volume(const FragmentCore &a, const Pose &pa, const Volume &v); // the same against the terrain (volume space)

private:
	// Builds a fragment from `g` so that local = g metres + shift: crop to the solid samples plus a 2-sample
	// margin, put sample 0 on voxel 1 and build through Volume::edit(MESH, BUILD) as mesh_grid does.
	static std::shared_ptr<FragmentCore> build(const SdfGrid &g, Vec3 shift, const Volume &rules);
	void rebuild_bounds(); // reads vol, then takes the lock: never called with the lock held

	mutable std::shared_mutex mtx;
	Bounds b = {{0, 0, 0}, {-1, -1, -1}};
};

// `pose` maps vol metres to common space. For each of the 6 axes whose neighbour sample is air, the surface
// distance along that axis is interpolated to 127.5 and stepped 0.25 cell further; the point is mapped into b
// and accepted when its trilinear density is >= 127.5. `out` is the most solid of the 8 samples around it.
bool probe_contact(const Volume &a, const Pose &pa, int x, int y, int z, const Volume &b, const Pose &pb, int out[3]);

} // namespace dkv