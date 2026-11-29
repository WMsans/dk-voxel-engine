// SimSet: the terrain Sim, one Sim per tracked fragment, and the contact pass between touching cells.
// Godot-free (see selftest.cpp).
#include "core/chemistry/sim_set.h"

#include "core/voxel_volume.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace dkv::chem {

namespace {

// probe_contact maps volume coordinates (sample * cell); a fragment's Pose maps its local frame. local =
// volume + origin, so the volume pose is the fragment's pose shifted by its origin.
Pose volume_pose(const Pose &p, const Vec3 &o) {
	Pose q = p;
	q.t = p.t + Vec3(o.x * p.b[0] + o.y * p.b[1] + o.z * p.b[2], o.x * p.b[3] + o.y * p.b[4] + o.z * p.b[5],
			o.x * p.b[6] + o.y * p.b[7] + o.z * p.b[8]);
	return q;
}

uint64_t ckey(int x, int y, int z) {
	const uint64_t ox = (uint64_t)(uint32_t)(x + (1 << 20)) & 0x1fffff;
	const uint64_t oy = (uint64_t)(uint32_t)(y + (1 << 20)) & 0x1fffff;
	const uint64_t oz = (uint64_t)(uint32_t)(z + (1 << 20)) & 0x1fffff;
	return ox | oy << 21 | oz << 42;
}

const int N6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};

bool surface(const Volume &v, int x, int y, int z) {
	for (const auto &d : N6)
		if (v.get(x + d[0], y + d[1], z + d[2]).d < 128) return true;
	return false;
}

struct Body {
	Sim *sim;
	const Volume *vol;
	Pose vp;
	int index;
	Vec3 lo, hi;
	const std::vector<Zone> *zones;
};

bool overlap(const Body &a, const Body &b) {
	if (a.lo.x > a.hi.x || b.lo.x > b.hi.x) return false;
	return a.lo.x <= b.hi.x && b.lo.x <= a.hi.x && a.lo.y <= b.hi.y && b.lo.y <= a.hi.y && a.lo.z <= b.hi.z &&
			b.lo.z <= a.hi.z;
}

struct ActiveCell {
	int x, y, z;
	const float *v;
};

struct PairKey {
	int ba, bb;
	int ax, ay, az, bx, by, bz;
	bool operator==(const PairKey &o) const {
		return ba == o.ba && bb == o.bb && ax == o.ax && ay == o.ay && az == o.az && bx == o.bx && by == o.by && bz == o.bz;
	}
};

struct PairHash {
	size_t operator()(const PairKey &k) const {
		uint64_t h = (uint32_t)k.ba * 0x9e3779b97f4a7c15ull ^ (uint32_t)k.bb * 0xc2b2ae3d27d4eb4full;
		h ^= (uint32_t)k.ax * 0x165667b19e3779f9ull; h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
		h ^= (uint32_t)k.ay * 0x9e3779b97f4a7c15ull; h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
		h ^= (uint32_t)k.az * 0xc2b2ae3d27d4eb4full; h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
		h ^= (uint32_t)k.bx * 0x165667b19e3779f9ull; h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
		h ^= (uint32_t)k.by * 0x9e3779b97f4a7c15ull; h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
		h ^= (uint32_t)k.bz * 0xc2b2ae3d27d4eb4full; h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull;
		return (size_t)h;
	}
};

struct WriteKey {
	Sim *sim;
	int x, y, z;
	bool operator==(const WriteKey &o) const { return sim == o.sim && x == o.x && y == o.y && z == o.z; }
};

struct WriteHash {
	size_t operator()(const WriteKey &k) const {
		uint64_t h = (uint64_t)(uintptr_t)k.sim * 0x9e3779b97f4a7c15ull;
		h ^= ckey(k.x, k.y, k.z);
		h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull; h ^= h >> 32;
		return (size_t)h;
	}
};

// The target cell's accumulated writes: its current deviation (null = at rest), zone flag and the
// ContactOut the pair functions filled.
struct Write {
	Sim *sim;
	int x, y, z;
	bool in_zone;
	bool done;
	const float *v;
	ContactOut out;
};

float final_value(const Write &w, int f) {
	const float v0 = w.v ? w.v[f] : 0.0f;
	float nv = v0;
	if (w.out.frac[f] > 0) nv += (w.out.wsum[f] - v0 * w.out.frac[f]) / std::max(1.0f, w.out.frac[f]);
	if (w.out.raised[f] > nv) nv = w.out.raised[f];
	return nv;
}

// A resting target activates only when the combined change clears the field's epsilon.
bool above_epsilon(const Write &w) {
	for (int f = 0; f < FIELD_COUNT; f++)
		if (std::fabs(final_value(w, f)) > FIELDS[f]->epsilon) return true;
	return false;
}

ContactCell make_cell(Sim &sim, const Volume &vol, int x, int y, int z, const float *v) {
	const uint8_t m = sim.material_of(vol.get(x, y, z));
	ContactCell c{sim.props[m], v, {}};
	for (int f = 0; f < FIELD_COUNT; f++) c.rest[f] = FIELDS[f]->rest ? FIELDS[f]->rest(c.p, sim.world) : 0.0f;
	return c;
}

const float *find_dev(const std::unordered_map<uint64_t, ActiveCell> &m, int x, int y, int z) {
	auto it = m.find(ckey(x, y, z));
	return it == m.end() ? nullptr : it->second.v;
}

Write &get_write(std::unordered_map<WriteKey, Write, WriteHash> &writes, Sim *sim, int x, int y, int z, bool in_zone, const ContactCell &c) {
	WriteKey k{sim, x, y, z};
	auto it = writes.find(k);
	if (it != writes.end()) return it->second;
	Write w;
	w.sim = sim;
	w.x = x; w.y = y; w.z = z;
	w.in_zone = in_zone;
	w.done = false;
	w.v = c.v;
	return writes.emplace(k, w).first->second;
}

// World box of source sample positions that can reach target T via probe_contact.
// Fragment T.lo/T.hi already include 1 cell around solid samples; probe reach (<= 1.25 cells) plus
// rotated trilinear reach (<= sqrt(3) cells) adds up to < 3 cells from solid samples (2 from T.lo/T.hi).
void target_box(const Body &T, float cell, Vec3 &lo, Vec3 &hi) {
	const float pad = (T.index == 0 ? 3.0f : 2.0f) * cell;
	lo = Vec3(T.lo.x - pad, T.lo.y - pad, T.lo.z - pad);
	hi = Vec3(T.hi.x + pad, T.hi.y + pad, T.hi.z + pad);
}

bool in_box(Vec3 p, Vec3 lo, Vec3 hi) {
	return p.x >= lo.x && p.x <= hi.x && p.y >= lo.y && p.y <= hi.y && p.z >= lo.z && p.z <= hi.z;
}

void find_pairs(const Body &A, const Body &B, const std::unordered_map<uint64_t, ActiveCell> &aa,
		const std::unordered_map<uint64_t, ActiveCell> &ab, std::vector<PairKey> &pairs,
		std::unordered_set<PairKey, PairHash> &seen) {
	const float cell = A.vol->cell;
	Vec3 blo, bhi, alo, ahi;
	target_box(B, cell, blo, bhi);
	target_box(A, cell, alo, ahi);

	auto probe_into = [&](const Body &S, const Body &T, int x, int y, int z, Vec3 tlo, Vec3 thi, bool s_is_a) {
		const float scell = S.vol->cell;
		if (!in_box(S.vp.to(Vec3(x * scell, y * scell, z * scell)), tlo, thi)) return;
		if (!surface(*S.vol, x, y, z)) return;
		int out[3];
		if (!probe_contact(*S.vol, S.vp, x, y, z, *T.vol, T.vp, out)) return;
		PairKey k = s_is_a ? PairKey{A.index, B.index, x, y, z, out[0], out[1], out[2]}
						   : PairKey{A.index, B.index, out[0], out[1], out[2], x, y, z};
		if (seen.insert(k).second) pairs.push_back(k);
	};

	if (A.index == 0) {
		const int clo[3] = {(int)std::floor(blo.x / cell), (int)std::floor(blo.y / cell), (int)std::floor(blo.z / cell)};
		const int chi[3] = {(int)std::ceil(bhi.x / cell), (int)std::ceil(bhi.y / cell), (int)std::ceil(bhi.z / cell)};
		A.sim->each_stored_in(clo, chi, [&](int x, int y, int z, const float *) {
			probe_into(A, B, x, y, z, blo, bhi, true);
		});
	} else {
		for (const auto &kv : aa) {
			const ActiveCell &a = kv.second;
			probe_into(A, B, a.x, a.y, a.z, blo, bhi, true);
		}
	}
	for (const auto &kv : ab) {
		const ActiveCell &b = kv.second;
		probe_into(B, A, b.x, b.y, b.z, alo, ahi, false);
	}
}

size_t count_in_zone(Sim &s) {
	size_t n = 0;
	s.each_stored([&](int x, int y, int z, const float *) {
		if (s.in_zone(x, y, z)) n++;
	});
	return n;
}

bool world_aabb(const FragmentCore &f, const Pose &p, Vec3 &lo, Vec3 &hi) {
	const FragmentCore::Bounds b = f.bounds();
	if (b.hi[0] < 0) return false;
	lo = Vec3(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
	hi = Vec3(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
	// bounds().lo is 0 by construction (rebuild_bounds starts it there), so scan the solid samples.
	for (int z = 0; z <= b.hi[2]; z++)
		for (int y = 0; y <= b.hi[1]; y++)
			for (int x = 0; x <= b.hi[0]; x++) {
				if (f.vol.get(x, y, z).d < 128) continue;
				const Vec3 w = p.to(f.sample_pos(x, y, z));
				lo = Vec3(std::min(lo.x, w.x), std::min(lo.y, w.y), std::min(lo.z, w.z));
				hi = Vec3(std::max(hi.x, w.x), std::max(hi.y, w.y), std::max(hi.z, w.z));
			}
	return hi.x >= lo.x;
}

bool same_pose(const Pose &a, const Pose &b) {
	if (a.t.x != b.t.x || a.t.y != b.t.y || a.t.z != b.t.z) return false;
	for (int i = 0; i < 9; i++)
		if (a.b[i] != b.b[i]) return false;
	return true;
}

} // namespace

SimSet::SimSet(float cell) : cell_(cell), terrain_(cell) {}

void SimSet::put(int id, std::shared_ptr<FragmentCore> core, const Pose &pose, std::vector<SeedCell> seed) {
	Frag &f = frags_[id];
	f.core = std::move(core);
	f.pose = pose;
	f.seed = std::move(seed);
	const FragmentCore::Bounds b = f.core->bounds();
	const int size[3] = {std::max(0, b.hi[0] + 1), std::max(0, b.hi[1] + 1), std::max(0, b.hi[2] + 1)};
	f.sim = std::make_unique<Sim>(cell_, size);
	std::copy(props_, props_ + 256, f.sim->props);
	f.sim->world = world_;
	f.sim->water_id = -1;
	f.sim->defer_removal = true;
	f.cap = 0;
	f.begun = false;
	f.seed_pending = false;
	f.aabb_valid = false;
	f.vox_version = 0;
	f.vox_valid = false;
	if (!f.seed.empty()) f.sim->seed(f.seed);
}

void SimSet::move(int id, const Pose &pose) {
	auto it = frags_.find(id);
	if (it != frags_.end()) it->second.pose = pose;
}

void SimSet::remove(int id) { frags_.erase(id); }

const Sim *SimSet::fragment(int id) const {
	auto it = frags_.find(id);
	return it == frags_.end() ? nullptr : it->second.sim.get();
}

std::vector<int> SimSet::fragment_ids() const {
	std::vector<int> ids;
	ids.reserve(frags_.size());
	for (const auto &kv : frags_) ids.push_back(kv.first);
	return ids;
}

bool SimSet::pose(int id, Pose &out) const {
	auto it = frags_.find(id);
	if (it == frags_.end()) return false;
	out = it->second.pose;
	return true;
}

bool SimSet::frag_volume_pose(int id, Pose &out) const {
	auto it = frags_.find(id);
	if (it == frags_.end() || !it->second.core) return false;
	out = volume_pose(it->second.pose, it->second.core->origin);
	return true;
}

bool SimSet::frag_aabb(Frag &f, Vec3 &lo, Vec3 &hi) {
	const uint64_t v = f.core->bounds().version;
	if (f.aabb_valid && f.aabb_version == v && same_pose(f.aabb_pose, f.pose)) {
		lo = f.aabb_lo;
		hi = f.aabb_hi;
		return hi.x >= lo.x;
	}
	const bool has = world_aabb(*f.core, f.pose, f.aabb_lo, f.aabb_hi);
	f.aabb_pose = f.pose;
	f.aabb_version = v;
	f.aabb_valid = true;
	lo = f.aabb_lo;
	hi = f.aabb_hi;
	return has;
}

void SimSet::set_rules(const MaterialProps table[256], const World &w, int water_id) {
	std::copy(table, table + 256, props_);
	world_ = w;
	water_id_ = water_id;
	std::copy(props_, props_ + 256, terrain_.props);
	terrain_.world = w;
	terrain_.water_id = water_id;
	for (auto &kv : frags_) {
		std::copy(props_, props_ + 256, kv.second.sim->props);
		kv.second.sim->world = w;
		kv.second.sim->water_id = -1;
	}
}

void SimSet::set_flood(Vec3 up, float height) {
	flood_ = true;
	flood_up_ = up;
	flood_height_ = height;
}

void SimSet::clear_flood() { flood_ = false; }

void SimSet::set_up(Vec3 up) {
	up_ = up;
	nearest_up_cell(up, terrain_.up_cell);
}

void SimSet::begin_fragment(Frag &f, float dt) {
	const float *b = f.pose.b;
	nearest_up_cell(Vec3(up_.x * b[0] + up_.y * b[3] + up_.z * b[6], up_.x * b[1] + up_.y * b[4] + up_.z * b[7],
					up_.x * b[2] + up_.y * b[5] + up_.z * b[8]),
			f.sim->up_cell);
	f.sim->world.cell_cap = f.cap;
	if (!f.vox_valid || f.core->bounds().version != f.vox_version) {
		int size[3];
		f.vox_version = f.core->copy(vox_scratch_, size);
		f.sim->set_voxels(vox_scratch_, size);
		f.vox_valid = true;
	}
	f.sim->begin(f.zones, f.elements, dt);
	f.seed.clear(); // the Sim has taken them
	f.seed_pending = false;
	f.begun = true;
	++stepped_;
}

void SimSet::tick(const Volume &vol, const std::vector<Zone> &zones, float dt, std::vector<CellChange> &out,
		std::unordered_map<int, std::vector<CellChange>> &fragment_out) {
	stepped_ = 0;
	fragment_out.clear();

	terrain_.outside_water = nullptr;
	if (flood_) terrain_.outside_water = [this](Vec3 p) { return flood_up_.dot(p) < flood_height_; };

	std::unordered_set<ChunkKey, ChunkKeyHash> water_chunks;
	if (!frags_.empty() && vol.water_id >= 0) {
		const std::vector<ChunkKey> wc = vol.water_chunks();
		if (!wc.empty()) water_chunks.insert(wc.begin(), wc.end());
	}

	// The fragment's local zones, elements and water hook. A Sim cell centre is the sample's true position, so
	// the local frame is the volume frame shifted half a cell: local = volume + 0.5 * cell.
	const Vec3 shift(cell_ * 0.5f, cell_ * 0.5f, cell_ * 0.5f);
	std::vector<std::pair<float, int>> order;
	order.reserve(frags_.size());
	for (auto &kv : frags_) {
		Frag &f = kv.second;
		f.begun = false;
		f.zones.clear();
		f.elements.clear();
		const Pose vp = volume_pose(f.pose, f.core->origin);
		for (const Zone &z : zones) {
			Zone l;
			l.center = vp.from(z.center) + shift;
			l.radius = z.radius;
			f.zones.push_back(l);
		}
		Vec3 lo, hi;
		const bool has = frag_aabb(f, lo, hi);
		for (const auto &ekv : terrain_.all_elements()) {
			const Element &e = ekv.second;
			const float R = e.shape == SPHERE ? e.half.x : e.shape == CYLINDER ? std::sqrt(e.half.x * e.half.x + e.half.y * e.half.y) : e.half.len();
			if (has && !(e.center.x + R < lo.x || e.center.x - R > hi.x || e.center.y + R < lo.y || e.center.y - R > hi.y ||
						e.center.z + R < lo.z || e.center.z - R > hi.z)) {
				Element l = e;
				l.center = vp.from(e.center) + shift;
				const float *P = vp.b;
				for (int i = 0; i < 3; i++)
					for (int j = 0; j < 3; j++) {
						float s = 0;
						for (int k = 0; k < 3; k++) s += P[k * 3 + i] * e.basis[k * 3 + j];
						l.basis[i * 3 + j] = s;
					}
				f.elements.push_back(l);
			}
		}
		// Only set outside_water when the piece's box reaches the flood plane or a terrain chunk holding water;
		// dry pieces keep a null hook and pay no lookup.
		bool need_flood = false;
		bool need_water = false;
		if (has) {
			if (flood_) {
				const Vec3 p(flood_up_.x >= 0 ? lo.x : hi.x, flood_up_.y >= 0 ? lo.y : hi.y,
						flood_up_.z >= 0 ? lo.z : hi.z);
				need_flood = flood_up_.dot(p) < flood_height_ + 1e-4f;
			}
			if (!water_chunks.empty()) {
				const int cx0 = floordiv((int)std::lround((lo.x - 1e-3f) / cell_), CHUNK);
				const int cy0 = floordiv((int)std::lround((lo.y - 1e-3f) / cell_), CHUNK);
				const int cz0 = floordiv((int)std::lround((lo.z - 1e-3f) / cell_), CHUNK);
				const int cx1 = floordiv((int)std::lround((hi.x + 1e-3f) / cell_), CHUNK);
				const int cy1 = floordiv((int)std::lround((hi.y + 1e-3f) / cell_), CHUNK);
				const int cz1 = floordiv((int)std::lround((hi.z + 1e-3f) / cell_), CHUNK);
				for (int cz = cz0; cz <= cz1 && !need_water; cz++)
					for (int cy = cy0; cy <= cy1 && !need_water; cy++)
						for (int cx = cx0; cx <= cx1 && !need_water; cx++)
							if (water_chunks.count(ChunkKey(cx, cy, cz))) need_water = true;
			}
		}
		if (need_flood || need_water) {
			const Volume *volp = &vol;
			f.sim->outside_water = [this, volp, vp, shift, need_flood, need_water](Vec3 local) {
				const Vec3 world = vp.to(local - shift);
				return (need_flood && flood_up_.dot(world) < flood_height_) || (need_water && volp->in_liquid(world));
			};
		} else if (f.sim->outside_water) {
			f.sim->outside_water = nullptr;
		}
		float best = std::numeric_limits<float>::max();
		if (has) {
			const Vec3 c = (lo + hi) * 0.5f;
			for (const Zone &z : zones) best = std::min(best, (c - z.center).len());
		}
		order.push_back({best, kv.first});
	}
	std::sort(order.begin(), order.end(), [](const std::pair<float, int> &a, const std::pair<float, int> &b) {
		return a.first < b.first || (a.first == b.first && a.second < b.second);
	});

	// The terrain gets the cap first; the fragments share what is left, nearest the zone first. 0 = unlimited,
	// so a set cap leaves at most what is left, keeping one cell back for every fragment still to step.
	terrain_.begin(vol, zones, {}, dt);
	const bool capped = world_.cell_cap != 0;
	cap_left_ = world_.cell_cap;
	if (capped) {
		const size_t used = count_in_zone(terrain_);
		cap_left_ = cap_left_ > used ? cap_left_ - used : 0;
	}
	size_t left = 0;
	for (const auto &o : order) left += dirty(frags_[o.second]) ? 1 : 0;
	for (const auto &o : order) {
		Frag &f = frags_[o.second];
		if (!dirty(f)) continue;
		const size_t reserve = left > 0 ? left - 1 : 0;
		f.cap = capped ? (cap_left_ > reserve ? cap_left_ - reserve : cap_left_) : 0;
		--left;
		if (capped && !f.cap) continue; // nothing left: this fragment waits for the next tick
		begin_fragment(f, dt);
		if (capped) {
			// count_in_zone counts active cells, skipped ones included: the cap is what actually stepped.
			const size_t used = std::min(count_in_zone(*f.sim), f.cap);
			cap_left_ = cap_left_ > used ? cap_left_ - used : 0;
		}
	}

	terrain_.rules(dt);
	for (const auto &o : order) {
		Frag &f = frags_[o.second];
		if (f.begun) f.sim->rules(dt);


	}

	contact_pass(vol, zones, dt);

	terrain_.end(out);
	for (auto &kv : frags_) {
		std::vector<CellChange> changes;
		if (kv.second.begun) {
			kv.second.sim->end(changes);
			// A fragment has no liquid of its own: melting into the terrain's water id removes the cell.
			if (water_id_ >= 0)
				for (CellChange &ch : changes)
					if (ch.to == water_id_) ch.to = REMOVE;
		}
		fragment_out[kv.first] = std::move(changes);
	}
}

void SimSet::contact_pass(const Volume &vol, const std::vector<Zone> &zones, float dt) {
	if (!CONTACT_COUNT) return;

	std::vector<Body> bodies;
	Body terrain_body;
	terrain_body.sim = &terrain_;
	terrain_body.vol = &vol;
	terrain_body.index = 0;
	terrain_body.zones = &zones;
	terrain_body.lo = Vec3(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
	terrain_body.hi = Vec3(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
	for (const ChunkKey &k : vol.loaded_chunks()) {
		const Vec3 o = vol.chunk_origin(k.x, k.y, k.z);
		const Vec3 e = o + Vec3(CHUNK * vol.cell, CHUNK * vol.cell, CHUNK * vol.cell);
		terrain_body.lo = Vec3(std::min(terrain_body.lo.x, o.x), std::min(terrain_body.lo.y, o.y), std::min(terrain_body.lo.z, o.z));
		terrain_body.hi = Vec3(std::max(terrain_body.hi.x, e.x), std::max(terrain_body.hi.y, e.y), std::max(terrain_body.hi.z, e.z));
	}
	bodies.push_back(terrain_body);

	std::unordered_map<Sim *, Frag *> frag_of;
	std::vector<int> ids;
	ids.reserve(frags_.size());
	for (const auto &kv : frags_) ids.push_back(kv.first);
	std::sort(ids.begin(), ids.end());
	for (int id : ids) {
		Frag &f = frags_[id];
		Body b;
		b.sim = f.sim.get();
		b.vol = &f.core->vol;
		b.vp = volume_pose(f.pose, f.core->origin);
		b.index = (int)bodies.size();
		b.zones = &f.zones;
		Vec3 lo, hi;
		if (frag_aabb(f, lo, hi)) {
			const float m = cell_;
			b.lo = Vec3(lo.x - m, lo.y - m, lo.z - m);
			b.hi = Vec3(hi.x + m, hi.y + m, hi.z + m);
		} else {
			b.lo = Vec3(0, 0, 0);
			b.hi = Vec3(-1, -1, -1);
		}
		frag_of[b.sim] = &f;
		bodies.push_back(b);
	}

	// Broadphase: the terrain is unbounded (its loaded chunks are the world bounds), fragments pair by AABB.
	std::vector<std::pair<int, int>> bpairs;
	for (int i = 1; i < (int)bodies.size(); i++) {
		if (overlap(bodies[0], bodies[i])) bpairs.push_back({0, i});
		for (int j = i + 1; j < (int)bodies.size(); j++)
			if (overlap(bodies[i], bodies[j])) bpairs.push_back({i, j});
	}
	if (bpairs.empty()) return;

	for (int d = 0; d < CONTACT_COUNT; d++) {
		const ContactDef &def = *CONTACTS[d];
		if (!def.pair) continue;
		for (int pass = 0; pass < def.passes; pass++) {
			std::unordered_map<Sim *, std::unordered_map<uint64_t, ActiveCell>> active;
			for (const Body &b : bodies) {
				auto &m = active[b.sim];
				b.sim->each_stored([&](int x, int y, int z, const float *v) {
					m[ckey(x, y, z)] = ActiveCell{x, y, z, v};
				});
			}

			std::vector<PairKey> pairs;
			std::unordered_set<PairKey, PairHash> seen;
			for (const auto &bp : bpairs)
				find_pairs(bodies[bp.first], bodies[bp.second], active[bodies[bp.first].sim], active[bodies[bp.second].sim], pairs, seen);

			// A canonical order (world positions, not ids or hash order) makes the accumulated writes identical
			// however the caller inserted the fragments.
			auto wkey = [&](const PairKey &k) {
				const Body &A = bodies[k.ba];
				const Body &B = bodies[k.bb];
				const Vec3 a = A.vp.to(Vec3((k.ax + 0.5f) * cell_, (k.ay + 0.5f) * cell_, (k.az + 0.5f) * cell_));
				const Vec3 b = B.vp.to(Vec3((k.bx + 0.5f) * cell_, (k.by + 0.5f) * cell_, (k.bz + 0.5f) * cell_));
				return std::array<float, 6>{a.x, a.y, a.z, b.x, b.y, b.z};
			};
			std::sort(pairs.begin(), pairs.end(), [&](const PairKey &p, const PairKey &q) { return wkey(p) < wkey(q); });

			auto in_zone = [&](const Body &B, int x, int y, int z) {
				const Vec3 p((x + 0.5f) * cell_, (y + 0.5f) * cell_, (z + 0.5f) * cell_);
				for (const Zone &zn : *B.zones)
					if ((p - zn.center).len() <= zn.radius) return true;
				return false;
			};
			std::unordered_map<WriteKey, Write, WriteHash> writes;
			for (const PairKey &k : pairs) {
				const Body &A = bodies[k.ba];
				const Body &B = bodies[k.bb];
				ContactCell fromA = make_cell(*A.sim, *A.vol, k.ax, k.ay, k.az, find_dev(active[A.sim], k.ax, k.ay, k.az));
				ContactCell toB = make_cell(*B.sim, *B.vol, k.bx, k.by, k.bz, find_dev(active[B.sim], k.bx, k.by, k.bz));
				Write &wB = get_write(writes, B.sim, k.bx, k.by, k.bz, in_zone(B, k.bx, k.by, k.bz), toB);
				def.pair(fromA, toB, wB.out, dt);
				Write &wA = get_write(writes, A.sim, k.ax, k.ay, k.az, in_zone(A, k.ax, k.ay, k.az), fromA);
				def.pair(toB, fromA, wA.out, dt);
			}

			// Apply: a resting target activates only when the change exceeds the field's epsilon and it is in a
			// zone; a fragment that was skipped gets its begin() now, before the write can take hold.
			std::unordered_map<Sim *, std::vector<Write *>> by_sim;
			for (auto &kv : writes) by_sim[kv.first.sim].push_back(&kv.second);
			for (auto &kv : by_sim) {
				Sim &sim = *kv.first;
				auto fit = frag_of.find(&sim);
				if (fit != frag_of.end() && !fit->second->begun) {
					Frag &f = *fit->second;
					// A clean fragment has no copied chunks: a zero seed roots each target cell's chunk so the
					// write below can take hold. Only a write above the field's epsilon may activate a cell, so the
					// epsilon decision comes before any seed.
					std::vector<Write *> hot;
					for (Write *w : kv.second)
						if (w->in_zone && above_epsilon(*w)) hot.push_back(w);
					if (!hot.empty()) {
						for (Write *w : hot) {
							SeedCell sc;
							sc.x = w->x; sc.y = w->y; sc.z = w->z;
							for (int fi = 0; fi < FIELD_COUNT; fi++) sc.v[fi] = 0;
							f.sim->seed({sc});
						}
						if (world_.cell_cap) f.cap = cap_left_;
						if (!world_.cell_cap || f.cap) begin_fragment(f, dt);
						else f.seed_pending = true; // no cap left: the seeds wait for the next begin
						if (world_.cell_cap) {
							const size_t used = std::min(count_in_zone(sim), f.cap);
							cap_left_ = cap_left_ > used ? cap_left_ - used : 0;
						}
					}
				}
				for (Write *w : kv.second) {
					if (w->v || !w->in_zone) continue;
					if (above_epsilon(*w)) sim.activate(w->x, w->y, w->z);
				}
				std::unordered_map<uint64_t, float *> ptrs;
				sim.each_active([&](Sim::Cell &c) { ptrs[ckey(c.x, c.y, c.z)] = c.v; });
				bool received = false;
				for (Write *w : kv.second) {
					if (!w->in_zone) continue;
					auto it = ptrs.find(ckey(w->x, w->y, w->z));
					if (it == ptrs.end() || !it->second) continue;
					float *v = it->second;
					for (int f = 0; f < FIELD_COUNT; f++) v[f] = final_value(*w, f);
					w->done = true;
					received = true;
				}
				// A target whose chunk was not copied (the terrain at rest, or a fragment the source only just
				// touched) takes the write as a seed for the next begin, so it is never lost.
				for (Write *w : kv.second) {
					if (w->done || !w->in_zone || pass + 1 < def.passes) continue;
					if (!w->v && !above_epsilon(*w)) continue; // a resting target below epsilon stays at rest
					SeedCell sc;
					sc.x = w->x; sc.y = w->y; sc.z = w->z;
					for (int f = 0; f < FIELD_COUNT; f++) sc.v[f] = final_value(*w, f) - (w->v ? w->v[f] : 0.0f);
					sim.seed({sc});
					if (fit != frag_of.end()) fit->second->seed_pending = true;
				}
				if (received && def.after) def.after(sim, dt);
			}
		}
	}
}

} // namespace dkv::chem