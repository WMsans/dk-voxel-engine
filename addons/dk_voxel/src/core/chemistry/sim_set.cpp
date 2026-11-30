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
	q.t = p.to(o);
	return q;
}

uint64_t ckey(int x, int y, int z) {
	const uint64_t ox = (uint64_t)(uint32_t)(x + (1 << 20)) & 0x1fffff;
	const uint64_t oy = (uint64_t)(uint32_t)(y + (1 << 20)) & 0x1fffff;
	const uint64_t oz = (uint64_t)(uint32_t)(z + (1 << 20)) & 0x1fffff;
	return ox | oy << 21 | oz << 42;
}

struct Body {
	int id;
	Sim *sim;
	const Pose vp;
	int index;
	Vec3 lo, hi;
	Vec3 local_lo, local_hi;
	uint64_t version;
	const std::vector<Zone> *zones;
};

bool overlap_box(Vec3 alo, Vec3 ahi, Vec3 blo, Vec3 bhi) {
	if (alo.x > ahi.x || blo.x > bhi.x) return false;
	return alo.x <= bhi.x && blo.x <= ahi.x && alo.y <= bhi.y && blo.y <= ahi.y && alo.z <= bhi.z &&
			blo.z <= ahi.z;
}

struct WriteKey {
	int body;
	int x, y, z;
	bool operator==(const WriteKey &o) const { return body == o.body && x == o.x && y == o.y && z == o.z; }
};

struct WriteHash {
	size_t operator()(const WriteKey &k) const {
		uint64_t h = (uint64_t)(uint32_t)k.body * 0x9e3779b97f4a7c15ull;
		h ^= ckey(k.x, k.y, k.z);
		h ^= h >> 29;
		h *= 0xbf58476d1ce4e5b9ull;
		h ^= h >> 32;
		return (size_t)h;
	}
};

// The target cell's accumulated writes: its current deviation (null = at rest), zone flag and the
// ContactOut the pair functions filled.
struct Write {
	int body;
	Sim *sim;
	int x, y, z;
	bool in_zone;
	bool done;
	const float *v;
	ContactOut out;
};

struct EntryOut {
	ContactOut toB;
	ContactOut toA;
	bool in_zone_a = false;
	bool in_zone_b = false;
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

ContactCell make_cell(Sim &sim, Voxel vox, const float *v) {
	const uint8_t m = sim.material_of(vox);
	ContactCell c{sim.props[m], v, {}};
	for (int f = 0; f < FIELD_COUNT; f++) c.rest[f] = FIELDS[f]->rest ? FIELDS[f]->rest(c.p, sim.world) : 0.0f;
	return c;
}

// World box of source sample positions that can reach target T via probe_contact.
void target_box(const Body &T, float cell, Vec3 &lo, Vec3 &hi) {
	const float pad = (T.index == 0 ? 3.0f : 2.0f) * cell;
	lo = Vec3(T.lo.x - pad, T.lo.y - pad, T.lo.z - pad);
	hi = Vec3(T.hi.x + pad, T.hi.y + pad, T.hi.z + pad);
}

bool in_box(Vec3 p, Vec3 lo, Vec3 hi) {
	return p.x >= lo.x && p.x <= hi.x && p.y >= lo.y && p.y <= hi.y && p.z >= lo.z && p.z <= hi.z;
}

size_t count_in_zone(Sim &s) {
	size_t n = 0;
	s.each_stored([&](int x, int y, int z, const float *) {
		if (s.in_zone(x, y, z)) n++;
	});
	return n;
}

bool same_pose(const Pose &a, const Pose &b) {
	if (a.t.x != b.t.x || a.t.y != b.t.y || a.t.z != b.t.z) return false;
	for (int i = 0; i < 9; i++)
		if (a.b[i] != b.b[i]) return false;
	return true;
}

struct EvalItem {
	std::array<float, 6> wkey;
	int ba, bb;
	int ax, ay, az, bx, by, bz;
	const float *va;
	const float *vb;
};

} // namespace

SimSet::SimSet(float cell) : cell_(cell), terrain_(cell) {}

void SimSet::set_helpers(int n) {
	n = std::max(0, n);
	if (n == helpers_) return;
	helpers_ = n;
	pool_ = n > 0 ? std::make_unique<TickPool>(n) : nullptr;
}

void SimSet::put(int id, std::shared_ptr<FragmentCore> core, const Pose &pose, std::vector<SeedCell> seed) {
	contacts_.drop(id);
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
	f.zones_ready = false;
	f.seed_pending = false;
	f.aabb_valid = false;
	f.local_valid = false;
	f.vox_version = 0;
	f.vox_valid = false;
	f.rest_valid = false;
	if (!f.seed.empty()) f.sim->seed(f.seed);
}

void SimSet::move(int id, const Pose &pose) {
	auto it = frags_.find(id);
	if (it != frags_.end()) it->second.pose = pose;
}

void SimSet::remove(int id) {
	contacts_.drop(id);
	frags_.erase(id);
}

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
	const FragmentCore::Bounds b = f.core->bounds();
	if (f.aabb_valid && f.aabb_version == b.version && same_pose(f.aabb_pose, f.pose)) {
		lo = f.aabb_lo;
		hi = f.aabb_hi;
		return hi.x >= lo.x;
	}
	if (!f.local_valid || f.local_version != b.version) {
		if (b.hi[0] < 0) {
			f.local_slo = Vec3(0, 0, 0);
			f.local_shi = Vec3(-1, -1, -1);
			f.local_lo = Vec3(0, 0, 0);
			f.local_hi = Vec3(-1, -1, -1);
			f.local_version = b.version;
		} else {
			const Voxel *vox = nullptr;
			std::vector<Voxel> local_scratch;
			int size[3] = {0, 0, 0};
			uint64_t ver = b.version;
			if (f.vox_valid && f.vox_version == b.version) {
				vox = f.sim->flat_voxels();
				const int *gs = f.sim->grid_size();
				size[0] = gs[0];
				size[1] = gs[1];
				size[2] = gs[2];
			} else {
				ver = f.core->copy(local_scratch, size);
				vox = local_scratch.data();
			}
			int slo_i[3] = {size[0], size[1], size[2]};
			int shi_i[3] = {-1, -1, -1};
			const int nx = size[0], ny = size[1], nz = size[2];
			for (int z = 0; z < nz; z++)
				for (int y = 0; y < ny; y++)
					for (int x = 0; x < nx; x++) {
						if (vox[(size_t)x + (size_t)nx * ((size_t)y + (size_t)ny * (size_t)z)].d < 128) continue;
						slo_i[0] = std::min(slo_i[0], x);
						slo_i[1] = std::min(slo_i[1], y);
						slo_i[2] = std::min(slo_i[2], z);
						shi_i[0] = std::max(shi_i[0], x);
						shi_i[1] = std::max(shi_i[1], y);
						shi_i[2] = std::max(shi_i[2], z);
					}
			if (shi_i[0] < slo_i[0]) {
				f.local_slo = Vec3(0, 0, 0);
				f.local_shi = Vec3(-1, -1, -1);
				f.local_lo = Vec3(0, 0, 0);
				f.local_hi = Vec3(-1, -1, -1);
			} else {
				f.local_slo = f.core->sample_pos(slo_i[0], slo_i[1], slo_i[2]);
				f.local_shi = f.core->sample_pos(shi_i[0], shi_i[1], shi_i[2]);
				f.local_lo = Vec3(slo_i[0] * cell_, slo_i[1] * cell_, slo_i[2] * cell_);
				f.local_hi = Vec3(shi_i[0] * cell_, shi_i[1] * cell_, shi_i[2] * cell_);
			}
			f.local_version = ver;
		}
		f.local_valid = true;
	}
	if (f.local_shi.x < f.local_slo.x) {
		f.aabb_lo = Vec3(0, 0, 0);
		f.aabb_hi = Vec3(-1, -1, -1);
	} else {
		Vec3 wlo(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
		Vec3 whi(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
		for (int c = 0; c < 8; c++) {
			const Vec3 w = f.pose.to(Vec3((c & 1) ? f.local_shi.x : f.local_slo.x, (c & 2) ? f.local_shi.y : f.local_slo.y,
					(c & 4) ? f.local_shi.z : f.local_slo.z));
			wlo = Vec3(std::min(wlo.x, w.x), std::min(wlo.y, w.y), std::min(wlo.z, w.z));
			whi = Vec3(std::max(whi.x, w.x), std::max(whi.y, w.y), std::max(whi.z, w.z));
		}
		f.aabb_lo = wlo;
		f.aabb_hi = whi;
	}
	f.aabb_pose = f.pose;
	f.aabb_version = f.local_version;
	f.aabb_valid = true;
	lo = f.aabb_lo;
	hi = f.aabb_hi;
	return hi.x >= lo.x;
}

void SimSet::ensure_voxels(Frag &f) {
	if (f.vox_valid && f.core->bounds().version == f.vox_version) return;
	int size[3];
	std::vector<Voxel> scratch;
	f.vox_version = f.core->copy(scratch, size);
	f.sim->set_voxels(scratch, size);
	f.vox_valid = true;
	f.rest_valid = false;
}

void SimSet::setup_zones(Frag &f, const std::vector<Zone> &zones) {
	if (f.zones_ready) return;
	f.zones.clear();
	f.zones.reserve(zones.size());
	const Pose vp = volume_pose(f.pose, f.core->origin);
	const Vec3 shift(cell_ * 0.5f, cell_ * 0.5f, cell_ * 0.5f);
	for (const Zone &z : zones) {
		Zone l;
		l.center = vp.from(z.center) + shift;
		l.radius = z.radius;
		f.zones.push_back(l);
	}
	f.zones_ready = true;
}

void SimSet::setup_water_hook(Frag &f, const Volume &vol, const std::unordered_set<ChunkKey, ChunkKeyHash> &water_chunks,
		Vec3 lo, Vec3 hi, bool has) {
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
		const Pose vp = volume_pose(f.pose, f.core->origin);
		const Vec3 shift(cell_ * 0.5f, cell_ * 0.5f, cell_ * 0.5f);
		f.sim->outside_water = [this, volp, vp, shift, need_flood, need_water](Vec3 local) {
			const Vec3 world = vp.to(local - shift);
			return (need_flood && flood_up_.dot(world) < flood_height_) || (need_water && volp->in_liquid(world));
		};
	} else if (f.sim->outside_water) {
		f.sim->outside_water = nullptr;
	}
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
		kv.second.rest_valid = false;
	}
}

void SimSet::fragment_rest_totals(int id, int &solid_count, double rest_sum[FIELD_COUNT]) {
	auto it = frags_.find(id);
	if (it == frags_.end()) {
		solid_count = 0;
		for (int f = 0; f < FIELD_COUNT; f++) rest_sum[f] = 0.0;
		return;
	}
	Frag &frag = it->second;
	if (!frag.vox_valid || (frag.core && frag.vox_version != frag.core->bounds().version)) ensure_voxels(frag);
	if (!frag.rest_valid) {
		frag.solid_count = 0;
		for (int f = 0; f < FIELD_COUNT; f++) frag.rest_sum[f] = 0.0;
		const Voxel *fv = frag.sim->flat_voxels();
		const size_t n = frag.sim->grid_cells();
		if (fv && n > 0) {
			for (size_t i = 0; i < n; i++) {
				const Voxel v = fv[i];
				if (!frag.sim->holds_state(v)) continue;
				frag.solid_count++;
				const uint8_t m = frag.sim->material_of(v);
				const MaterialProps &mp = frag.sim->props[m];
				for (int f = 0; f < FIELD_COUNT; f++)
					if (FIELDS[f]->rest) frag.rest_sum[f] += FIELDS[f]->rest(mp, frag.sim->world);
			}
		}
		frag.rest_valid = true;
	}
	solid_count = frag.solid_count;
	for (int f = 0; f < FIELD_COUNT; f++) rest_sum[f] = frag.rest_sum[f];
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
	ensure_voxels(f);
	f.sim->begin(f.zones, f.elements, dt);
	f.seed.clear(); // the Sim has taken them
	f.seed_pending = false;
	f.begun = true;
	stepped_.fetch_add(1, std::memory_order_relaxed);
}

void SimSet::tick(const Volume &vol, const std::vector<Zone> &zones, float dt, std::vector<CellChange> &out,
		std::unordered_map<int, std::vector<CellChange>> &fragment_out) {
	stepped_.store(0, std::memory_order_relaxed);
	fragment_out.clear();

	terrain_.outside_water = nullptr;
	if (flood_) terrain_.outside_water = [this](Vec3 p) { return flood_up_.dot(p) < flood_height_; };

	std::unordered_set<ChunkKey, ChunkKeyHash> water_chunks;
	if (!frags_.empty() && vol.water_id >= 0) {
		const std::vector<ChunkKey> wc = vol.water_chunks();
		if (!wc.empty()) water_chunks.insert(wc.begin(), wc.end());
	}

	// Only pieces that will step set up zones, elements, water hook and up.
	const auto &elems = terrain_.all_elements();
	const bool has_elems = !elems.empty();
	const Vec3 shift(cell_ * 0.5f, cell_ * 0.5f, cell_ * 0.5f);
	std::vector<int> step_ids;
	for (auto &kv : frags_) {
		Frag &f = kv.second;
		f.begun = false;
		f.zones_ready = false;
		if (!f.elements.empty()) f.elements.clear();
		Vec3 lo, hi;
		bool has = false;
		bool have_aabb = false;
		if (has_elems) {
			has = frag_aabb(f, lo, hi);
			have_aabb = true;
			if (has) {
				const Pose vp = volume_pose(f.pose, f.core->origin);
				for (const auto &ekv : elems) {
					const Element &e = ekv.second;
					const float R = e.shape == SPHERE ? e.half.x : e.shape == CYLINDER ? std::sqrt(e.half.x * e.half.x + e.half.y * e.half.y) : e.half.len();
					if (!(e.center.x + R < lo.x || e.center.x - R > hi.x || e.center.y + R < lo.y || e.center.y - R > hi.y ||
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
			}
		}
		if (!dirty(f)) {
			if (f.sim->outside_water) f.sim->outside_water = nullptr;
			continue;
		}
		if (!have_aabb) has = frag_aabb(f, lo, hi);
		setup_zones(f, zones);
		setup_water_hook(f, vol, water_chunks, lo, hi, has);
		step_ids.push_back(kv.first);
	}

	// The terrain gets the cap first; the fragments share what is left, nearest the zone first only when the cap can bind.
	terrain_.begin(vol, zones, {}, dt);
	const bool capped = world_.cell_cap != 0;
	cap_left_ = world_.cell_cap;
	if (capped) {
		const size_t used = count_in_zone(terrain_);
		cap_left_ = cap_left_ > used ? cap_left_ - used : 0;
	}
	if (!step_ids.empty()) {
		size_t sum_total = 0;
		if (capped) {
			for (int id : step_ids) sum_total += std::max<size_t>(1, frags_[id].sim->grid_cells());
		}
		if (capped && sum_total > cap_left_) {
			if (step_ids.size() > 1) {
				std::vector<std::pair<float, int>> order;
				order.reserve(step_ids.size());
				for (int id : step_ids) {
					Frag &f = frags_[id];
					Vec3 lo, hi;
					float best = std::numeric_limits<float>::max();
					if (frag_aabb(f, lo, hi)) {
						const Vec3 c = (lo + hi) * 0.5f;
						for (const Zone &z : zones) best = std::min(best, (c - z.center).len());
					}
					order.push_back({best, id});
				}
				std::sort(order.begin(), order.end(), [](const std::pair<float, int> &a, const std::pair<float, int> &b) {
					return a.first < b.first || (a.first == b.first && a.second < b.second);
				});
				for (size_t i = 0; i < order.size(); i++) step_ids[i] = order[i].second;
			}
			size_t left = step_ids.size();
			for (int id : step_ids) {
				Frag &f = frags_[id];
				const size_t reserve = left > 0 ? left - 1 : 0;
				f.cap = cap_left_ > reserve ? cap_left_ - reserve : cap_left_;
				--left;
				if (!f.cap) continue; // nothing left: this fragment waits for the next tick
				begin_fragment(f, dt);
				// count_in_zone counts active cells, skipped ones included: the cap is what actually stepped.
				const size_t used = std::min(count_in_zone(*f.sim), f.cap);
				cap_left_ = cap_left_ > used ? cap_left_ - used : 0;
			}
		} else {
			std::vector<Frag *> step_frags;
			step_frags.reserve(step_ids.size());
			for (int id : step_ids) step_frags.push_back(&frags_[id]);
			std::vector<size_t> used(step_frags.size(), 0);
			run_pool((int)step_frags.size(), [&](int i) {
				Frag &f = *step_frags[i];
				f.cap = 0;
				begin_fragment(f, dt);
				if (capped) used[i] = count_in_zone(*f.sim);
			});
			if (capped) {
				for (size_t u : used) cap_left_ = cap_left_ > u ? cap_left_ - u : 0;
			}
		}
	}

	std::vector<Sim *> rule_sims;
	rule_sims.reserve(step_ids.size() + 1);
	rule_sims.push_back(&terrain_);
	for (int id : step_ids) {
		Frag &f = frags_[id];
		if (f.begun) rule_sims.push_back(f.sim.get());
	}
	run_pool((int)rule_sims.size(), [&](int i) { rule_sims[i]->rules(dt); });

	contact_pass(vol, zones, dt, water_chunks);

	terrain_.end(out);
	struct EndItem {
		int id;
		Frag *frag;
	};
	std::vector<EndItem> begun_frags;
	for (auto &kv : frags_)
		if (kv.second.begun) begun_frags.push_back({kv.first, &kv.second});
	std::vector<std::vector<CellChange>> per_frag(begun_frags.size());
	run_pool((int)begun_frags.size(), [&](int i) {
		std::vector<CellChange> &changes = per_frag[i];
		begun_frags[i].frag->sim->end(changes);
		// A fragment has no liquid of its own: melting into the terrain's water id removes the cell.
		if (water_id_ >= 0)
			for (CellChange &ch : changes)
				if (ch.to == water_id_) ch.to = REMOVE;
	});
	for (size_t i = 0; i < begun_frags.size(); i++)
		if (!per_frag[i].empty()) fragment_out[begun_frags[i].id] = std::move(per_frag[i]);
}

void SimSet::contact_pass(const Volume &vol, const std::vector<Zone> &zones, float dt,
		const std::unordered_set<ChunkKey, ChunkKeyHash> &water_chunks) {
	contacts_.begin_tick();
	if (!CONTACT_COUNT || frags_.empty()) return;

	const bool terrain_active = terrain_.active_count() > 0;
	bool any_frag_active = false;
	for (const auto &kv : frags_) {
		if (kv.second.sim->active_count() > 0) {
			any_frag_active = true;
			break;
		}
	}
	if (!terrain_active && !any_frag_active) return;

	// When every fragment is at rest, only terrain contacts can wake one. Skip BoxGrid and TickPool
	// unless at least one fragment overlaps the terrain's active world box; build BoxGrid lazily only
	// if a terrain contact wakes a fragment during a pass.
	Vec3 tact_lo(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
	Vec3 tact_hi(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
	if (!any_frag_active) {
		terrain_.each_stored([&](int x, int y, int z, const float *) {
			const Vec3 w(x * cell_, y * cell_, z * cell_);
			tact_lo = Vec3(std::min(tact_lo.x, w.x), std::min(tact_lo.y, w.y), std::min(tact_lo.z, w.z));
			tact_hi = Vec3(std::max(tact_hi.x, w.x), std::max(tact_hi.y, w.y), std::max(tact_hi.z, w.z));
		});
		if (tact_hi.x < tact_lo.x) return;
		const float tpad = 3.0f * cell_ + 1e-4f;
		tact_lo = tact_lo - Vec3(tpad, tpad, tpad);
		tact_hi = tact_hi + Vec3(tpad, tpad, tpad);
		bool any_overlap = false;
		for (auto &kv : frags_) {
			Vec3 lo, hi;
			if (frag_aabb(kv.second, lo, hi) && overlap_box(lo, hi, tact_lo, tact_hi)) {
				any_overlap = true;
				break;
			}
		}
		if (!any_overlap) return;
	}

	terrain_cache_.begin_tick(vol);

	std::vector<Body> bodies;
	std::vector<Frag *> body_frag;
	bodies.reserve(frags_.size() + 1);
	body_frag.reserve(frags_.size() + 1);
	Vec3 tlo(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
	Vec3 thi(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
	for (const ChunkKey &k : vol.loaded_chunks()) {
		const Vec3 o = vol.chunk_origin(k.x, k.y, k.z);
		const Vec3 e = o + Vec3(CHUNK * vol.cell, CHUNK * vol.cell, CHUNK * vol.cell);
		tlo = Vec3(std::min(tlo.x, o.x), std::min(tlo.y, o.y), std::min(tlo.z, o.z));
		thi = Vec3(std::max(thi.x, e.x), std::max(thi.y, e.y), std::max(thi.z, e.z));
	}
	bodies.push_back(Body{0, &terrain_, Pose{}, 0, tlo, thi, Vec3(0, 0, 0), Vec3(-1, -1, -1), 0, &zones});
	body_frag.push_back(nullptr);

	std::vector<int> ids;
	ids.reserve(frags_.size());
	for (const auto &kv : frags_) ids.push_back(kv.first);
	std::sort(ids.begin(), ids.end());

	std::vector<std::pair<int, int>> bpairs;
	for (int id : ids) {
		Frag &f = frags_[id];
		Vec3 lo, hi;
		Vec3 blo(0, 0, 0), bhi(-1, -1, -1);
		const bool has_box = frag_aabb(f, lo, hi);
		if (has_box) {
			const float m = cell_;
			blo = Vec3(lo.x - m, lo.y - m, lo.z - m);
			bhi = Vec3(hi.x + m, hi.y + m, hi.z + m);
		}
		const Pose vp = volume_pose(f.pose, f.core->origin);
		const int idx = (int)bodies.size();
		bodies.push_back(Body{id, f.sim.get(), vp, idx, blo, bhi, f.local_lo, f.local_hi, f.aabb_version, &f.zones});
		body_frag.push_back(&f);
		if (!any_frag_active && has_box && overlap_box(lo, hi, tact_lo, tact_hi) &&
				overlap_box(bodies[0].lo, bodies[0].hi, blo, bhi)) {
			bpairs.emplace_back(0, idx);
		}
	}

	bool full_bpairs_built = false;
	auto ensure_full_bpairs = [&]() {
		if (full_bpairs_built) return;
		bpairs.clear();
		std::vector<Aabb> frag_boxes;
		frag_boxes.reserve(bodies.size() - 1);
		for (size_t i = 1; i < bodies.size(); i++) {
			if (overlap_box(bodies[0].lo, bodies[0].hi, bodies[i].lo, bodies[i].hi)) bpairs.emplace_back(0, (int)i);
			frag_boxes.push_back(Aabb{bodies[i].lo, bodies[i].hi});
		}
		for (const auto &p : grid_.pairs(frag_boxes)) bpairs.emplace_back(p.first + 1, p.second + 1);
		full_bpairs_built = true;
	};
	if (any_frag_active) ensure_full_bpairs();
	if (bpairs.empty()) return;

	struct PrepareCtx {
		SimSet *set;
		Frag *frag;
	};
	auto prepare_fn = [](void *ctx, const Voxel *&vox, int size[3]) -> bool {
		PrepareCtx *pc = static_cast<PrepareCtx *>(ctx);
		pc->set->ensure_voxels(*pc->frag);
		vox = pc->frag->sim->flat_voxels();
		const int *gs = pc->frag->sim->grid_size();
		size[0] = gs[0];
		size[1] = gs[1];
		size[2] = gs[2];
		return true;
	};

	std::vector<Vec3> act_lo(bodies.size()), act_hi(bodies.size());
	std::vector<uint8_t> act_has(bodies.size(), 0);
	std::vector<PrepareCtx> pctx(bodies.size());
	for (size_t i = 1; i < bodies.size(); i++) pctx[i] = PrepareCtx{this, body_frag[i]};

	auto make_cb = [&](const Body &B) {
		ContactBody cb{};
		cb.id = B.id;
		cb.is_terrain = B.index == 0;
		cb.vp = B.vp;
		cb.world_lo = B.lo;
		cb.world_hi = B.hi;
		cb.local_lo = B.local_lo;
		cb.local_hi = B.local_hi;
		cb.version = B.version;
		cb.cell = cell_;
		if (cb.is_terrain) {
			cb.terrain = &terrain_cache_;
		} else {
			Frag &f = *body_frag[B.index];
			if (f.vox_valid && f.vox_version == B.version) {
				cb.vox = B.sim->flat_voxels();
				const int *gs = B.sim->grid_size();
				cb.size[0] = gs[0];
				cb.size[1] = gs[1];
				cb.size[2] = gs[2];
			} else {
				cb.prepare = prepare_fn;
				cb.ctx = &pctx[B.index];
			}
		}
		return cb;
	};

	auto has_active_in = [&](const Body &S, const Body &T) -> bool {
		if (S.sim->active_count() == 0) return false;
		Vec3 tlo_b, thi_b;
		target_box(T, cell_, tlo_b, thi_b);
		const float tpad = 3.0f * cell_;
		const Vec3 tloc_lo = T.local_lo - Vec3(tpad, tpad, tpad);
		const Vec3 tloc_hi = T.local_hi + Vec3(tpad, tpad, tpad);
		auto in_target = [&](Vec3 w) {
			if (!in_box(w, tlo_b, thi_b)) return false;
			if (T.index > 0) return in_box(T.vp.from(w), tloc_lo, tloc_hi);
			return true;
		};
		if (S.index == 0) {
			const int clo[3] = {(int)std::floor(tlo_b.x / cell_), (int)std::floor(tlo_b.y / cell_), (int)std::floor(tlo_b.z / cell_)};
			const int chi[3] = {(int)std::ceil(thi_b.x / cell_), (int)std::ceil(thi_b.y / cell_), (int)std::ceil(thi_b.z / cell_)};
			bool hit = false;
			S.sim->each_stored_in(clo, chi, [&](int x, int y, int z, const float *) {
				if (!hit && in_target(Vec3(x * cell_, y * cell_, z * cell_))) hit = true;
			});
			return hit;
		}
		if (!act_has[S.index] || !overlap_box(act_lo[S.index], act_hi[S.index], tlo_b, thi_b)) return false;
		bool hit = false;
		S.sim->each_stored([&](int x, int y, int z, const float *) {
			if (!hit && in_target(S.vp.to(Vec3(x * cell_, y * cell_, z * cell_)))) hit = true;
		});
		return hit;
	};

	std::vector<EvalItem> eval_list;
	for (int d = 0; d < CONTACT_COUNT; d++) {
		const ContactDef &def = *CONTACTS[d];
		if (!def.pair) continue;
		for (int pass = 0; pass < def.passes; pass++) {
			if (any_frag_active) {
				ensure_full_bpairs();
				run_pool((int)bodies.size() - 1, [&](int idx) {
					const size_t i = (size_t)idx + 1;
					if (bodies[i].sim->active_count() == 0) {
						act_has[i] = 0;
						return;
					}
					Vec3 alo(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
					Vec3 ahi(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
					const Pose &vp = bodies[i].vp;
					bodies[i].sim->each_stored([&](int x, int y, int z, const float *) {
						const Vec3 w = vp.to(Vec3(x * cell_, y * cell_, z * cell_));
						alo = Vec3(std::min(alo.x, w.x), std::min(alo.y, w.y), std::min(alo.z, w.z));
						ahi = Vec3(std::max(ahi.x, w.x), std::max(ahi.y, w.y), std::max(ahi.z, w.z));
					});
					act_lo[i] = alo;
					act_hi[i] = ahi;
					act_has[i] = ahi.x >= alo.x ? 1 : 0;
				});
			}

			eval_list.clear();
			for (const auto &bp : bpairs) {
				const Body &A = bodies[bp.first];
				const Body &B = bodies[bp.second];
				if (A.sim->active_count() == 0 && B.sim->active_count() == 0) continue;
				if (!has_active_in(A, B) && !has_active_in(B, A)) continue;

				const std::vector<ContactEntry> &entries = contacts_.list(make_cb(A), make_cb(B));
				for (const ContactEntry &e : entries) {
					const float *va = A.sim->stored(e.a[0], e.a[1], e.a[2]);
					const float *vb = B.sim->stored(e.b[0], e.b[1], e.b[2]);
					if (!(((e.probe & 1) && va) || ((e.probe & 2) && vb))) continue;
					const Vec3 wa = A.vp.to(Vec3((e.a[0] + 0.5f) * cell_, (e.a[1] + 0.5f) * cell_, (e.a[2] + 0.5f) * cell_));
					const Vec3 wb = B.vp.to(Vec3((e.b[0] + 0.5f) * cell_, (e.b[1] + 0.5f) * cell_, (e.b[2] + 0.5f) * cell_));
					eval_list.push_back(EvalItem{{wa.x, wa.y, wa.z, wb.x, wb.y, wb.z}, bp.first, bp.second, e.a[0], e.a[1], e.a[2],
							e.b[0], e.b[1], e.b[2], va, vb});
				}
			}
			// eval_list only depends on current Sim state and bpairs, never on d or pass, so an empty
			// list means every remaining pass in this tick will also be empty.
			if (eval_list.empty()) return;

			// A canonical order (world positions, not ids or hash order) makes the accumulated writes identical
			// however the caller inserted the fragments.
			std::sort(eval_list.begin(), eval_list.end(), [](const EvalItem &p, const EvalItem &q) {
				if (p.wkey != q.wkey) return p.wkey < q.wkey;
				if (p.ba != q.ba) return p.ba < q.ba;
				if (p.bb != q.bb) return p.bb < q.bb;
				if (p.ax != q.ax) return p.ax < q.ax;
				if (p.ay != q.ay) return p.ay < q.ay;
				if (p.az != q.az) return p.az < q.az;
				if (p.bx != q.bx) return p.bx < q.bx;
				if (p.by != q.by) return p.by < q.by;
				return p.bz < q.bz;
			});

			// Pre-populate zones, fragment voxel copies, and terrain cache chunks so parallel evaluation is read-only.
			std::vector<uint8_t> body_used(bodies.size(), 0);
			for (const EvalItem &it : eval_list) {
				body_used[it.ba] = 1;
				body_used[it.bb] = 1;
				if (it.ba == 0) terrain_cache_.get(it.ax, it.ay, it.az);
				if (it.bb == 0) terrain_cache_.get(it.bx, it.by, it.bz);
			}
			for (size_t bi = 1; bi < bodies.size(); bi++) {
				if (!body_used[bi]) continue;
				Frag &f = *body_frag[bi];
				if (!f.zones_ready) setup_zones(f, zones);
				if (!f.vox_valid || f.vox_version != bodies[bi].version) ensure_voxels(f);
			}

			auto in_zone_ro = [&](const Body &B, int x, int y, int z) {
				const Vec3 p((x + 0.5f) * cell_, (y + 0.5f) * cell_, (z + 0.5f) * cell_);
				for (const Zone &zn : *B.zones)
					if ((p - zn.center).len() <= zn.radius) return true;
				return false;
			};
			auto read_voxel_ro = [&](const Body &B, int x, int y, int z) -> Voxel {
				if (B.index == 0) return terrain_cache_.get_cached(x, y, z);
				return B.sim->voxel(x, y, z);
			};

			constexpr int EVAL_BLOCK = 64;
			const int total_eval = (int)eval_list.size();
			const int num_blocks = (total_eval + EVAL_BLOCK - 1) / EVAL_BLOCK;
			std::vector<EntryOut> entry_outs(total_eval);
			run_pool(num_blocks, [&](int blk) {
				const int start = blk * EVAL_BLOCK;
				const int end = std::min(total_eval, start + EVAL_BLOCK);
				for (int idx = start; idx < end; idx++) {
					const EvalItem &it = eval_list[idx];
					const Body &A = bodies[it.ba];
					const Body &B = bodies[it.bb];
					const ContactCell fromA = make_cell(*A.sim, read_voxel_ro(A, it.ax, it.ay, it.az), it.va);
					const ContactCell toB = make_cell(*B.sim, read_voxel_ro(B, it.bx, it.by, it.bz), it.vb);
					EntryOut &eo = entry_outs[idx];
					eo.in_zone_b = in_zone_ro(B, it.bx, it.by, it.bz);
					eo.in_zone_a = in_zone_ro(A, it.ax, it.ay, it.az);
					def.pair(fromA, toB, eo.toB, dt);
					def.pair(toB, fromA, eo.toA, dt);
				}
			});

			std::vector<Write> writes;
			writes.reserve(total_eval);
			std::unordered_map<WriteKey, size_t, WriteHash> write_map;
			write_map.reserve(total_eval);
			auto merge_write = [&](int body_idx, int x, int y, int z, bool in_zone, const float *v, const ContactOut &co) {
				const WriteKey k{body_idx, x, y, z};
				auto [it, inserted] = write_map.emplace(k, writes.size());
				if (inserted) {
					Write w{};
					w.body = body_idx;
					w.sim = bodies[body_idx].sim;
					w.x = x;
					w.y = y;
					w.z = z;
					w.in_zone = in_zone;
					w.done = false;
					w.v = v;
					w.out = co;
					writes.push_back(w);
				} else {
					Write &w = writes[it->second];
					for (int f = 0; f < FIELD_COUNT; f++) {
						w.out.wsum[f] += co.wsum[f];
						w.out.frac[f] += co.frac[f];
						if (co.raised[f] > w.out.raised[f]) w.out.raised[f] = co.raised[f];
					}
				}
			};
			for (int idx = 0; idx < total_eval; idx++) {
				const EvalItem &it = eval_list[idx];
				const EntryOut &eo = entry_outs[idx];
				merge_write(it.bb, it.bx, it.by, it.bz, eo.in_zone_b, it.vb, eo.toB);
				merge_write(it.ba, it.ax, it.ay, it.az, eo.in_zone_a, it.va, eo.toA);
			}

			// Apply: a resting target activates only when the change exceeds the field's epsilon and it is in a
			// zone; a fragment that was skipped gets its begin() now, before the write can take hold.
			std::vector<std::vector<size_t>> by_body(bodies.size());
			std::vector<int> target_bodies;
			for (size_t wi = 0; wi < writes.size(); wi++) {
				const int b = writes[wi].body;
				if (by_body[b].empty()) target_bodies.push_back(b);
				by_body[b].push_back(wi);
			}
			std::sort(target_bodies.begin(), target_bodies.end());

			auto wake_fragment = [&](int b) {
				Frag &f = *body_frag[b];
				if (f.begun) return;
				// A clean fragment has no copied chunks: a zero seed roots each target cell's chunk so the
				// write below can take hold. Only a write above the field's epsilon may activate a cell, so the
				// epsilon decision comes before any seed.
				std::vector<const Write *> hot;
				for (size_t wi : by_body[b]) {
					const Write *w = &writes[wi];
					if (w->in_zone && above_epsilon(*w)) hot.push_back(w);
				}
				if (hot.empty()) return;
				Vec3 lo, hi;
				const bool has = frag_aabb(f, lo, hi);
				setup_zones(f, zones);
				setup_water_hook(f, vol, water_chunks, lo, hi, has);
				for (const Write *w : hot) {
					SeedCell sc;
					sc.x = w->x;
					sc.y = w->y;
					sc.z = w->z;
					for (int fi = 0; fi < FIELD_COUNT; fi++) sc.v[fi] = 0;
					f.sim->seed({sc});
				}
				if (world_.cell_cap) f.cap = cap_left_;
				if (!world_.cell_cap || f.cap) begin_fragment(f, dt);
				else f.seed_pending = true; // no cap left: the seeds wait for the next begin
				if (world_.cell_cap) {
					const size_t used = std::min(count_in_zone(*f.sim), f.cap);
					cap_left_ = cap_left_ > used ? cap_left_ - used : 0;
				}
			};

			if (world_.cell_cap != 0) {
				for (int b : target_bodies)
					if (b > 0) wake_fragment(b);
			}

			auto apply_target = [&](int b) {
				if (world_.cell_cap == 0 && b > 0) wake_fragment(b);
				Sim &sim = *bodies[b].sim;
				for (size_t wi : by_body[b]) {
					const Write &w = writes[wi];
					if (w.v || !w.in_zone) continue;
					if (above_epsilon(w)) sim.activate(w.x, w.y, w.z);
				}
				std::unordered_map<uint64_t, float *> ptrs;
				sim.each_active([&](Sim::Cell &c) { ptrs[ckey(c.x, c.y, c.z)] = c.v; });
				bool received = false;
				for (size_t wi : by_body[b]) {
					Write &w = writes[wi];
					if (!w.in_zone) continue;
					auto it = ptrs.find(ckey(w.x, w.y, w.z));
					if (it == ptrs.end() || !it->second) continue;
					float *v = it->second;
					for (int f = 0; f < FIELD_COUNT; f++) v[f] = final_value(w, f);
					w.done = true;
					received = true;
				}
				// A target whose chunk was not copied (the terrain at rest, or a fragment the source only just
				// touched) takes the write as a seed for the next begin, so it is never lost.
				for (size_t wi : by_body[b]) {
					const Write &w = writes[wi];
					if (w.done || !w.in_zone || pass + 1 < def.passes) continue;
					if (!w.v && !above_epsilon(w)) continue; // a resting target below epsilon stays at rest
					SeedCell sc;
					sc.x = w.x;
					sc.y = w.y;
					sc.z = w.z;
					for (int f = 0; f < FIELD_COUNT; f++) sc.v[f] = final_value(w, f) - (w.v ? w.v[f] : 0.0f);
					sim.seed({sc});
					if (b > 0) body_frag[b]->seed_pending = true;
				}
				if (received && def.after) def.after(sim, dt);
			};

			run_pool((int)target_bodies.size(), [&](int ti) { apply_target(target_bodies[ti]); });
			if (!any_frag_active) {
				for (int b : target_bodies) {
					if (b > 0 && bodies[b].sim->active_count() > 0) {
						any_frag_active = true;
						break;
					}
				}
			}
		}
	}
}

} // namespace dkv::chem
