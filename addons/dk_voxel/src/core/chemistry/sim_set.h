// A terrain Sim plus one Sim per tracked fragment, and the contact pass between touching cells. Godot-free
// (see selftest.cpp). The terrain is volume space; a fragment's Sim is its own volume shifted half a cell, so
// a Sim cell's centre is the fragment sample's true position (see the .cpp).
#pragma once
#include "core/chemistry/sim.h"
#include "core/fragment_core.h"

#include <memory>
#include <unordered_map>
#include <vector>

namespace dkv::chem {

class SimSet {
public:
	explicit SimSet(float cell);

	Sim &terrain() { return terrain_; }
	void put(int id, std::shared_ptr<FragmentCore> core, const Pose &pose, std::vector<SeedCell> seed);
	void move(int id, const Pose &pose);
	void remove(int id);
	const Sim *fragment(int id) const;
	std::vector<int> fragment_ids() const;
	bool pose(int id, Pose &out) const;
	// The fragment's pose in its core's volume frame (its origin added), so a cell centre is (x + 0.5) * cell.
	bool frag_volume_pose(int id, Pose &out) const;
	void set_rules(const MaterialProps table[256], const World &w, int water_id); // terrain and all fragments
	void set_flood(Vec3 up, float height);                                      // terrain-volume space
	void clear_flood();
	void set_up(Vec3 up);                                                       // terrain-volume space
	void tick(const Volume &vol, const std::vector<Zone> &zones, float dt, std::vector<CellChange> &out,
			std::unordered_map<int, std::vector<CellChange>> &fragment_out);
	int stepped_fragments() const { return stepped_; } // in the last tick, for tests and stats

private:
	struct Frag {
		std::shared_ptr<FragmentCore> core;
		Pose pose;
		std::unique_ptr<Sim> sim;
		std::vector<SeedCell> seed;
		std::vector<Zone> zones;       // local, this tick
		std::vector<Element> elements; // local, this tick
		size_t cap = 0;
		bool begun = false;
		bool seed_pending = false; // a deferred contact write is waiting in the Sim's seeds
		// The world AABB of the solid samples, cached until the pose or the core's bounds version changes: the
		// at-rest tick must not scan every sample twice for pieces that never move or change.
		Vec3 aabb_lo, aabb_hi;
		Pose aabb_pose;
		uint64_t aabb_version = 0;
		bool aabb_valid = false;
		uint64_t vox_version = 0;
		bool vox_valid = false;
	};

	bool frag_aabb(Frag &f, Vec3 &lo, Vec3 &hi);

	void begin_fragment(Frag &f, float dt);
	void contact_pass(const Volume &vol, const std::vector<Zone> &zones, float dt);
	bool dirty(const Frag &f) const {
		return f.sim->active_count() > 0 || !f.seed.empty() || f.seed_pending || !f.elements.empty();
	}

	const float cell_;
	Sim terrain_;
	std::unordered_map<int, Frag> frags_;
	MaterialProps props_[256] = {};
	World world_;
	int water_id_ = -1;
	bool flood_ = false;
	Vec3 flood_up_;
	float flood_height_ = 0;
	Vec3 up_{0, 1, 0};
	size_t cap_left_ = 0;
	int stepped_ = 0;
	std::vector<Voxel> vox_scratch_;
};

} // namespace dkv::chem