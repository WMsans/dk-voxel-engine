#include "core/chemistry/sim.h"

#include "core/voxel_volume.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace dkv::chem {

Sim::Sim(float cell) : cell(cell) {}

uint64_t Sim::key(int x, int y, int z) {
	const uint64_t ox = (uint64_t)(uint32_t)(x + (1 << 20)) & 0x1fffff;
	const uint64_t oy = (uint64_t)(uint32_t)(y + (1 << 20)) & 0x1fffff;
	const uint64_t oz = (uint64_t)(uint32_t)(z + (1 << 20)) & 0x1fffff;
	return ox | oy << 21 | oz << 42;
}

int Sim::add_element(const Element &e, int id) {
	if (id > 0) {
		elements[id] = e;
		if (id >= next_element) next_element = id + 1;
		return id;
	}
	elements[next_element] = e;
	return next_element++;
}

void Sim::move_element(int id, Vec3 center, const float basis[9]) {
	auto it = elements.find(id);
	if (it == elements.end()) return;
	it->second.center = center;
	for (int i = 0; i < 9; i++) it->second.basis[i] = basis[i];
}

void Sim::remove_element(int id) {
	elements.erase(id);
}

int Sim::add_body(uint8_t material, Vec3 center, float radius, const float init[FIELD_COUNT], int id) {
	Body b{};
	b.material = material;
	b.center = center;
	b.radius = radius;
	for (int f = 0; f < FIELD_COUNT; f++) b.v[f] = init ? init[f] : 0.0f;
	if (id <= 0) id = next_body++;
	bodies[id] = b;
	return id;
}

void Sim::move_body(int id, Vec3 center) {
	auto it = bodies.find(id);
	if (it != bodies.end()) it->second.center = center;
}

void Sim::remove_body(int id) {
	bodies.erase(id);
	burned.erase(std::remove(burned.begin(), burned.end(), id), burned.end());
}

const Sim::Body *Sim::body(int id) const {
	auto it = bodies.find(id);
	return it == bodies.end() ? nullptr : &it->second;
}

std::vector<int> Sim::take_burned_out() {
	std::vector<int> out;
	out.swap(burned);
	for (int id : out) bodies.erase(id);
	return out;
}

const Sim::Sample *Sim::sample(const ChunkKey &k) const {
	auto it = samples.find(k);
	return it == samples.end() || it->second->tick != now ? nullptr : it->second.get();
}

Voxel Sim::voxel_at(int x, int y, int z) const {
	const Sample *s = sample(ChunkKey(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK)));
	return s ? s->vox[local(x, y, z)] : Voxel{};
}

bool Sim::point_in_zone(Vec3 p) const {
	if (!zones || zones->empty()) return false;
	for (const Zone &zn : *zones)
		if ((p - zn.center).len() <= zn.radius) return true;
	return false;
}

bool Sim::in_zone(int x, int y, int z) const {
	return point_in_zone(Vec3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell));
}

float Sim::absolute(const Cell &c, FieldId f) const {
	const float rest = FIELDS[f]->rest ? FIELDS[f]->rest(c.p, world) : 0.0f;
	return (c.v ? c.v[f] : 0.0f) + rest;
}

void Sim::set_absolute(Cell &c, FieldId f, float a) {
	if (!c.v) return;
	const float rest = FIELDS[f]->rest ? FIELDS[f]->rest(c.p, world) : 0.0f;
	c.v[f] = a - rest;
}

Sim::Cell *Sim::cell_at(int x, int y, int z) {
	const Voxel vox = voxel_at(x, y, z);
	if (!holds_state(vox)) return nullptr; // dry air holds no state
	const uint8_t m = material_of(vox);
	const MaterialProps &p = props[m];
	auto it = storage.find(ChunkKey(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK)));
	if (it != storage.end()) {
		const int idx = local(x, y, z);
		if (it->second->is_active.test(idx)) {
			ChemChunk &c = *it->second;
			return &nb.emplace(Cell{x, y, z, m, &c.v[idx][0], &c.dv[idx], p});
		}
	}
	return &nb.emplace(Cell{x, y, z, m, nullptr, nullptr, p}); // holds state, no storage: deviation 0
}

bool Sim::touches_water(int x, int y, int z) const {
	if (outside_water && outside_water(Vec3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell))) return true;
	if (water_id < 0) return false;
	return water_at(x, y, z) || water_at(x + 1, y, z) || water_at(x - 1, y, z) || water_at(x, y + 1, z) || water_at(x, y - 1, z) ||
			water_at(x, y, z + 1) || water_at(x, y, z - 1);
}

Sim::Cell *Sim::neighbor(const Cell &c, int dx, int dy, int dz) {
	return cell_at(c.x + dx, c.y + dy, c.z + dz);
}

void Sim::activate(int x, int y, int z) {
	if (!holds_state(voxel_at(x, y, z))) return;
	const ChunkKey k(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK));
	std::unique_ptr<ChemChunk> &c = storage[k];
	if (!c) c = std::make_unique<ChemChunk>();
	const int idx = local(x, y, z);
	if (c->is_active.test(idx)) return;
	c->is_active.set(idx);
	c->active.push_back((uint16_t)idx);
	for (int f = 0; f < FIELD_COUNT; f++) c->v[idx][f] = 0; // a cell that lost its state starts at rest
	c->dv[idx] = 0;
}

void Sim::transition(const Cell &c, int16_t to) {
	pending.push_back({c.x, c.y, c.z, c.material, to}); // the caller applies it to the Volume after the tick
}

float Sim::field(int x, int y, int z, FieldId f) const {
	auto it = storage.find(ChunkKey(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK)));
	if (it == storage.end()) return 0;
	const int idx = local(x, y, z);
	return it->second->is_active.test(idx) ? it->second->v[idx][f] : 0.0f;
}

size_t Sim::chunk_count() const {
	return storage.size();
}

size_t Sim::active_count() const {
	size_t n = 0;
	for (const auto &kv : storage) n += kv.second->active.size();
	return n;
}

void Sim::copy_voxels(const Volume &vol, const std::vector<Element> &extra) {
	++now;
	std::vector<ChunkKey> roots;
	roots.reserve(storage.size());
	for (const auto &kv : storage) roots.push_back(kv.first);
	auto root_element = [&](const Element &e) { // an element writes cells that had no storage, so its chunks are roots too
		int lo[3], hi[3];
		element_bounds(e, lo, hi);
		for (int z = floordiv(lo[2] - 1, CHUNK); z <= floordiv(hi[2] + 1, CHUNK); z++)
			for (int y = floordiv(lo[1] - 1, CHUNK); y <= floordiv(hi[1] + 1, CHUNK); y++)
				for (int x = floordiv(lo[0] - 1, CHUNK); x <= floordiv(hi[0] + 1, CHUNK); x++) roots.push_back(ChunkKey(x, y, z));
	};
	for (const auto &kv : elements) root_element(kv.second);
	for (const Element &e : extra) root_element(e);
	for (const SeedCell &s : seeds) roots.push_back(ChunkKey(floordiv(s.x, CHUNK), floordiv(s.y, CHUNK), floordiv(s.z, CHUNK)));
	for (const auto &kv : bodies) { // a body exchanges with cells that had no storage, so its chunks are roots too
		const Body &b = kv.second;
		const int lo0 = (int)std::floor((b.center.x - b.radius) / cell), hi0 = (int)std::ceil((b.center.x + b.radius) / cell);
		const int lo1 = (int)std::floor((b.center.y - b.radius) / cell), hi1 = (int)std::ceil((b.center.y + b.radius) / cell);
		const int lo2 = (int)std::floor((b.center.z - b.radius) / cell), hi2 = (int)std::ceil((b.center.z + b.radius) / cell);
		for (int z = floordiv(lo2, CHUNK); z <= floordiv(hi2, CHUNK); z++)
			for (int y = floordiv(lo1, CHUNK); y <= floordiv(hi1, CHUNK); y++)
				for (int x = floordiv(lo0, CHUNK); x <= floordiv(hi0, CHUNK); x++) roots.push_back(ChunkKey(x, y, z));
	}
	static const int NEAR[7][3] = {{0, 0, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
	for (const ChunkKey &k : roots)
		for (const auto &d : NEAR) {
			const ChunkKey nk(k.x + d[0], k.y + d[1], k.z + d[2]);
			std::unique_ptr<Sample> &s = samples[nk];
			if (!s) s = std::make_unique<Sample>();
			if (s->tick == now) continue; // already copied this tick
			if (vol.copy_chunk(nk.x, nk.y, nk.z, s->vox)) s->tick = now;
		}
	for (auto it = storage.begin(); it != storage.end();) { // an unloaded chunk takes its state with it
		if (!sample(it->first)) it = storage.erase(it);
		else ++it;
	}
	for (auto it = samples.begin(); it != samples.end();) { // forget chunks nobody asked about
		if (it->second->tick != now) it = samples.erase(it);
		else ++it;
	}
}

void Sim::drop_air() {
	for (auto &kv : storage) {
		ChemChunk &c = *kv.second;
		const Sample *s = sample(kv.first);
		size_t n = c.active.size();
		for (size_t i = 0; i < n;) {
			const int idx = c.active[i];
			if (s && holds_state(s->vox[idx])) {
				i++;
				continue;
			}
			c.is_active.reset(idx);
			c.active[i] = c.active[--n];
			c.dv[idx] = 0;
		}
		c.active.resize(n);
	}
}

void Sim::apply_seeds() {
	for (const SeedCell &s : seeds) {
		if (skipped.count(key(s.x, s.y, s.z))) continue; // over the cap
		if (!holds_state(voxel_at(s.x, s.y, s.z))) continue; // a seed on air is ignored
		activate(s.x, s.y, s.z);
		Cell *c = cell_at(s.x, s.y, s.z);
		if (!c || !c->v) continue;
		for (int f = 0; f < FIELD_COUNT; f++) c->v[f] += s.v[f];
	}
	seeds.clear();
}

void Sim::cap_cells() {
	skipped.clear();
	if (!zones || zones->empty() || !world.cell_cap) return;
	auto dist = [&](int x, int y, int z) {
		const Vec3 p((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell);
		float best = INFINITY;
		for (const Zone &zn : *zones) best = std::min(best, (p - zn.center).len());
		return best;
	};
	size_t n = 0;
	for (const auto &kv : storage)
		for (const int idx : kv.second->active) {
			const int x = kv.first.x * CHUNK + (idx & 15), y = kv.first.y * CHUNK + ((idx >> 4) & 15), z = kv.first.z * CHUNK + (idx >> 8);
			if (in_zone(x, y, z)) n++;
		}
	if (n <= world.cell_cap) return;
	std::vector<std::pair<float, uint64_t>> rank;
	rank.reserve(n);
	for (const auto &kv : storage)
		for (const int idx : kv.second->active) {
			const int x = kv.first.x * CHUNK + (idx & 15), y = kv.first.y * CHUNK + ((idx >> 4) & 15), z = kv.first.z * CHUNK + (idx >> 8);
			if (in_zone(x, y, z)) rank.push_back({dist(x, y, z), key(x, y, z)});
		}
	std::nth_element(rank.begin(), rank.begin() + world.cell_cap, rank.end());
	for (size_t i = world.cell_cap; i < rank.size(); i++) skipped.insert(rank[i].second);
}

void Sim::step_elements(float dt, const std::vector<Element> &extra) {
	for (const Element &e : extra) write_element(e, dt); // this tick only: no id, no life
	for (auto it = elements.begin(); it != elements.end();) {
		write_element(it->second, dt);
		it->second.life -= dt;
		if (it->second.life <= 0) it = elements.erase(it); // expired, inside a zone or not
		else ++it;
	}
}

void Sim::element_bounds(const Element &e, int lo[3], int hi[3]) const {
	const float R = e.shape == SPHERE ? e.half.x : e.shape == CYLINDER ? std::sqrt(e.half.x * e.half.x + e.half.y * e.half.y) : e.half.len();
	for (int i = 0; i < 3; i++) {
		lo[i] = (int)std::floor((e.center[i] - R) / cell) - 2;
		hi[i] = (int)std::ceil((e.center[i] + R) / cell) + 2;
	}
}

void Sim::write_element(const Element &e, float dt) {
	if (!zones || zones->empty()) return;
	const Vec3 c = e.center;
	const float *B = e.basis;
	int lo[3], hi[3];
	element_bounds(e, lo, hi);
	auto write = [&](int x, int y, int z) {
		if (skipped.count(key(x, y, z))) return; // over the cap: an element does not write into a skipped cell
		activate(x, y, z);
		Cell *cell = cell_at(x, y, z);
		if (!cell) return;
		for (int f = 0; f < FIELD_COUNT; f++) {
			if (!((e.mask >> f) & 1)) continue;
			const float a = absolute(*cell, (FieldId)f);
			set_absolute(*cell, (FieldId)f, a + (e.target[f] - a) * std::min(1.0f, e.rate * dt));
		}
	};
	bool inside_any = false;
	for (int z = lo[2]; z <= hi[2]; z++)
		for (int y = lo[1]; y <= hi[1]; y++)
			for (int x = lo[0]; x <= hi[0]; x++) {
				if (shape_sdf(e.shape, Vec3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell), c, e.half, B) >= 0) continue;
				inside_any = true;
				if (in_zone(x, y, z))
					write(x, y, z);
			}
	if (inside_any) return;
	// Too small to cover a cell centre: the cell holding the shape's centre takes the write.
	const int x = (int)std::floor(c.x / cell), y = (int)std::floor(c.y / cell), z = (int)std::floor(c.z / cell);
	if (in_zone(x, y, z)) write(x, y, z);
}

// The body step runs before RULES, so it cannot call 30_fire.cpp's rule; it shares that rule's ignition gate
// (chem.h) instead.
static const float BODY_IN_RATE = 2.0f;  // per second toward the mean of the cells inside
static const float BODY_OUT_RATE = 4.0f; // per second toward burn_temperature / its own fire_strength

void Sim::step_bodies(float dt) {
	for (auto &kv : bodies) {
		Body &b = kv.second;
		if (b.burned_out || !point_in_zone(b.center)) continue;
		const MaterialProps &p = props[b.material];

		int lo[3], hi[3];
		for (int i = 0; i < 3; i++) {
			lo[i] = (int)std::floor((b.center[i] - b.radius) / cell);
			hi[i] = (int)std::ceil((b.center[i] + b.radius) / cell);
		}
		auto inside = [&](int x, int y, int z) {
			return (Vec3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell) - b.center).len() <= b.radius;
		};

		// Burn is the body's own reaction progress and fire_strength is an offer, so neither is averaged:
		// a stone body over a fire borrows heat and an offer, but not the fire's remaining burn.
		float mean[FIELD_COUNT] = {};
		int n = 0;
		float offer = 0;
		for (int z = lo[2]; z <= hi[2]; z++)
			for (int y = lo[1]; y <= hi[1]; y++)
				for (int x = lo[0]; x <= hi[0]; x++) {
					if (!inside(x, y, z) || !in_zone(x, y, z)) continue;
					Cell *c = cell_at(x, y, z);
					if (!c) continue; // air
					n++;
					for (int f = 0; f < FIELD_COUNT; f++)
						if (f != F_burn && f != F_fire_strength) mean[f] += absolute(*c, (FieldId)f);
					if (c->v && c->v[F_burn] > 0) offer = std::max(offer, c->v[F_fire_strength]);
				}
		if (n) {
			for (int f = 0; f < FIELD_COUNT; f++) mean[f] /= n;
			const float pull = std::min(1.0f, BODY_IN_RATE * dt);
			for (int f = 0; f < FIELD_COUNT; f++)
				if (f != F_burn && f != F_fire_strength) b.v[f] += (mean[f] - b.v[f]) * pull;
		}
		if (offer > 0) b.v[F_fire_strength] = std::max(b.v[F_fire_strength], offer);

		// Parity with 30_fire: wetness above WET_OUT puts a burning body out. The ignition gate below already
		// rejects anything wetter than WET_IGNITION, so a soaked body cannot re-light in the same step.
		if (b.v[F_burn] > 0 && b.v[F_wetness] > WET_OUT) b.v[F_burn] = 0;
		if (b.v[F_burn] <= 0 && ignites(p, b.v[F_fire_strength], b.v[F_wetness], b.v[F_temperature])) {
			b.v[F_burn] = p.burn_duration;
			b.v[F_fire_strength] *= p.fire_spread;
		}

		if (b.v[F_burn] > 0) { // out: act like a heat and offer element over the cells inside
			const float rate = std::min(1.0f, BODY_OUT_RATE * dt);
			for (int z = lo[2]; z <= hi[2]; z++)
				for (int y = lo[1]; y <= hi[1]; y++)
					for (int x = lo[0]; x <= hi[0]; x++) {
						if (!inside(x, y, z) || !in_zone(x, y, z) || skipped.count(key(x, y, z))) continue;
						activate(x, y, z);
						Cell *c = cell_at(x, y, z);
						if (!c) continue;
						const float t = absolute(*c, F_temperature);
						set_absolute(*c, F_temperature, t + (p.burn_temperature - t) * rate);
						const float fs = absolute(*c, F_fire_strength);
						set_absolute(*c, F_fire_strength, fs + (b.v[F_fire_strength] - fs) * rate);
					}
		}

		if (b.v[F_burn] > 0) {
			b.v[F_burn] -= dt;
			if (b.v[F_burn] <= 0) { // no shrinking: the whole piece is gone
				b.v[F_burn] = 0;
				b.burned_out = true;
				burned.push_back(kv.first);
			}
		}
	}
}

void Sim::settle() {
	for (auto it = storage.begin(); it != storage.end();) {
		ChemChunk &c = *it->second;
		size_t n = c.active.size();
		for (size_t i = 0; i < n;) {
			const int idx = c.active[i];
			bool rest = true;
			for (int f = 0; f < FIELD_COUNT && rest; f++) rest = std::fabs(c.v[idx][f]) < FIELDS[f]->epsilon;
			if (!rest) {
				i++;
				continue;
			}
			c.is_active.reset(idx);
			c.active[i] = c.active[--n];
			c.dv[idx] = 0;
		}
		c.active.resize(n);
		if (c.active.empty()) it = storage.erase(it); // nothing active: the storage goes
		else ++it;
	}
}

void Sim::begin(const Volume &vol, const std::vector<Zone> &z, const std::vector<Element> &extra, float dt) {
	zones = &z;
	copy_voxels(vol, extra);
	drop_air();
	cap_cells();
	apply_seeds();
	step_elements(dt, extra);
	step_bodies(dt); // before the rules, as the body step requires
}

void Sim::rules(float dt) {
	for (int i = 0; i < RULE_COUNT; i++) RULES[i].fn(*this, dt);
}

void Sim::end(std::vector<CellChange> &out) {
	settle();
	zones = nullptr;
	out.insert(out.end(), pending.begin(), pending.end());
	pending.clear();
}

void Sim::tick(const Volume &vol, const std::vector<Zone> &z, float dt, std::vector<CellChange> &out) {
	static const std::vector<Element> none;
	begin(vol, z, none, dt);
	rules(dt);
	end(out);
}

void Sim::seed(std::vector<SeedCell> cells) {
	seeds.insert(seeds.end(), cells.begin(), cells.end());
}

} // namespace dkv::chem
