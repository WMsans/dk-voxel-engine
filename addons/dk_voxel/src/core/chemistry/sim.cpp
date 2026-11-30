#include "core/chemistry/sim.h"

#include "core/voxel_volume.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace dkv::chem {

namespace {

void clamp_to_volume(const Volume &vol, int lo[3], int hi[3]) {
	if (!vol.bounded) return;
	for (int i = 0; i < 3; i++) {
		lo[i] = std::max(lo[i], vol.bmin[i] * CHUNK);
		hi[i] = std::min(hi[i], vol.bmax[i] * CHUNK - 1);
	}
}

bool cell_in_volume(const Volume &vol, int x, int y, int z) {
	if (!vol.bounded) return true;
	return x >= vol.bmin[0] * CHUNK && x < vol.bmax[0] * CHUNK &&
			y >= vol.bmin[1] * CHUNK && y < vol.bmax[1] * CHUNK &&
			z >= vol.bmin[2] * CHUNK && z < vol.bmax[2] * CHUNK;
}

} // namespace

Sim::Sim(float cell) : cell(cell) {}

Sim::Sim(float cell, const int size[3])
	: cell(cell),
	  bounded(true),
	  size_{std::max(0, size[0]), std::max(0, size[1]), std::max(0, size[2])},
	  total_((size_t)size_[0] * (size_t)size_[1] * (size_t)size_[2]) {}

void nearest_up_cell(Vec3 up, int out[3]) {
	const float len = up.len();
	if (!(len > 1e-12f)) {
		out[0] = 0;
		out[1] = 2;
		out[2] = 0;
		return;
	}
	const Vec3 u = up * (1.0f / len);
	struct Cand {
		int8_t x, y, z;
		float inv_len;
	};
	static const std::vector<Cand> cands = [] {
		std::vector<Cand> v;
		v.reserve(62);
		for (int x = -2; x <= 2; x++)
			for (int y = -2; y <= 2; y++)
				for (int z = -2; z <= 2; z++) {
					const int d2 = x * x + y * y + z * z;
					if (d2 >= 3 && d2 <= 6) v.push_back({(int8_t)x, (int8_t)y, (int8_t)z, 1.0f / std::sqrt((float)d2)});
				}
		return v;
	}();
	float best = -2.0f;
	out[0] = 0;
	out[1] = 2;
	out[2] = 0;
	for (const Cand &c : cands) {
		const float d = (c.x * u.x + c.y * u.y + c.z * u.z) * c.inv_len;
		if (d > best) {
			best = d;
			out[0] = c.x;
			out[1] = c.y;
			out[2] = c.z;
		}
	}
}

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

const Sim::Sample *Sim::sample(const ChunkKey &k) const {
	auto it = samples.find(k);
	return it == samples.end() || it->second->tick != now ? nullptr : it->second.get();
}

Voxel Sim::voxel_at(int x, int y, int z) const {
	if (bounded) {
		if (!in_grid(x, y, z) || flat_vox.empty()) return Voxel{};
		return flat_vox[flat_idx(x, y, z)];
	}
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
	if (bounded) {
		const size_t idx = flat_idx(x, y, z);
		if (flat_fields && flat_fields->is_active[idx]) {
			return &nb.emplace(Cell{x, y, z, m, &flat_fields->v[idx * FIELD_COUNT], &flat_fields->dv[idx], p});
		}
		return &nb.emplace(Cell{x, y, z, m, nullptr, nullptr, p});
	}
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
	if (bounded) {
		const size_t idx = flat_idx(x, y, z);
		if (!flat_fields) {
			flat_fields = std::make_unique<FlatFields>();
			flat_fields->v = std::make_unique<float[]>(total_ * FIELD_COUNT);
			flat_fields->dv = std::make_unique<float[]>(total_);
			flat_fields->is_active = std::make_unique<uint8_t[]>(total_);
		}
		if (flat_fields->is_active[idx]) return;
		flat_fields->is_active[idx] = 1;
		flat_fields->active.push_back((int)idx);
		for (int f = 0; f < FIELD_COUNT; f++) flat_fields->v[idx * FIELD_COUNT + f] = 0;
		flat_fields->dv[idx] = 0;
		return;
	}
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

void Sim::transition(const Cell &c, int16_t to, bool exploded) {
	if (defer_removal) {
		if (removing.count(key(c.x, c.y, c.z))) return; // already on its way out
		removing.emplace(key(c.x, c.y, c.z), to);
		// Only a removal keeps radiating until the voxel actually goes: a melt or freeze leaves the cell solid.
		if (to == REMOVE && c.v) c.v[F_burn] = 0.001f;
	}
	pending.push_back({c.x, c.y, c.z, c.material, to, exploded}); // the caller applies it to the Volume after the tick
}

float Sim::field(int x, int y, int z, FieldId f) const {
	if (bounded) {
		if (!in_grid(x, y, z) || !flat_fields) return 0.0f;
		const size_t idx = flat_idx(x, y, z);
		return flat_fields->is_active[idx] ? flat_fields->v[idx * FIELD_COUNT + f] : 0.0f;
	}
	auto it = storage.find(ChunkKey(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK)));
	if (it == storage.end()) return 0;
	const int idx = local(x, y, z);
	return it->second->is_active.test(idx) ? it->second->v[idx][f] : 0.0f;
}

size_t Sim::chunk_count() const {
	return storage.size();
}

size_t Sim::active_count() const {
	if (bounded) return flat_fields ? flat_fields->active.size() : 0;
	size_t n = 0;
	for (const auto &kv : storage) n += kv.second->active.size();
	return n;
}

size_t Sim::bytes() const {
	if (bounded) {
		size_t total = flat_vox.capacity() * sizeof(Voxel);
		if (flat_fields) {
			total += total_ * (FIELD_COUNT * sizeof(float) + sizeof(float) + sizeof(uint8_t));
			total += flat_fields->active.capacity() * sizeof(int);
		}
		return total;
	}
	size_t total = storage.size() * sizeof(ChemChunk) + samples.size() * sizeof(Sample);
	for (const auto &kv : storage) total += kv.second->active.capacity() * sizeof(uint16_t);
	return total;
}

void Sim::set_voxels(const std::vector<Voxel> &src, const int src_size[3]) {
	if (!bounded || total_ == 0) return;
	if (src_size[0] == size_[0] && src_size[1] == size_[1] && src_size[2] == size_[2] && src.size() == total_) {
		flat_vox = src;
		return;
	}
	flat_vox.assign(total_, Voxel{});
	const int nx = std::min(size_[0], std::max(0, src_size[0]));
	const int ny = std::min(size_[1], std::max(0, src_size[1]));
	const int nz = std::min(size_[2], std::max(0, src_size[2]));
	if (nx == 0 || ny == 0 || nz == 0 || src.empty()) return;
	const int snx = src_size[0], sny = src_size[1];
	for (int z = 0; z < nz; z++)
		for (int y = 0; y < ny; y++)
			for (int x = 0; x < nx; x++)
				flat_vox[flat_idx(x, y, z)] = src[(size_t)x + (size_t)snx * ((size_t)y + (size_t)sny * (size_t)z)];
}

void Sim::copy_voxels(const Volume &vol, const std::vector<Element> &extra) {
	if (bounded) {
		if (total_ == 0) {
			flat_vox.clear();
			return;
		}
		flat_vox.assign(total_, Voxel{});
		Voxel buf[CHUNK_CELLS];
		for (int cz = 0; cz * CHUNK < size_[2]; cz++)
			for (int cy = 0; cy * CHUNK < size_[1]; cy++)
				for (int cx = 0; cx * CHUNK < size_[0]; cx++) {
					if (!vol.copy_chunk(cx, cy, cz, buf)) continue;
					const int x_end = std::min(CHUNK, size_[0] - cx * CHUNK);
					const int y_end = std::min(CHUNK, size_[1] - cy * CHUNK);
					const int z_end = std::min(CHUNK, size_[2] - cz * CHUNK);
					for (int vz = 0; vz < z_end; vz++)
						for (int vy = 0; vy < y_end; vy++)
							for (int vx = 0; vx < x_end; vx++)
								flat_vox[flat_idx(cx * CHUNK + vx, cy * CHUNK + vy, cz * CHUNK + vz)] =
										buf[local(vx, vy, vz)];
				}
		return;
	}
	++now;
	std::vector<ChunkKey> roots;
	roots.reserve(storage.size());
	for (const auto &kv : storage) roots.push_back(kv.first);
	auto root_element = [&](const Element &e) { // an element writes cells that had no storage, so its chunks are roots too
		int lo[3], hi[3];
		element_bounds(e, lo, hi);
		clamp_to_volume(vol, lo, hi);
		if (lo[0] > hi[0] || lo[1] > hi[1] || lo[2] > hi[2]) return;
		int cx0 = floordiv(lo[0] - 1, CHUNK), cx1 = floordiv(hi[0] + 1, CHUNK);
		int cy0 = floordiv(lo[1] - 1, CHUNK), cy1 = floordiv(hi[1] + 1, CHUNK);
		int cz0 = floordiv(lo[2] - 1, CHUNK), cz1 = floordiv(hi[2] + 1, CHUNK);
		if (vol.bounded) {
			cx0 = std::max(cx0, vol.bmin[0]); cx1 = std::min(cx1, vol.bmax[0] - 1);
			cy0 = std::max(cy0, vol.bmin[1]); cy1 = std::min(cy1, vol.bmax[1] - 1);
			cz0 = std::max(cz0, vol.bmin[2]); cz1 = std::min(cz1, vol.bmax[2] - 1);
		}
		for (int z = cz0; z <= cz1; z++)
			for (int y = cy0; y <= cy1; y++)
				for (int x = cx0; x <= cx1; x++) roots.push_back(ChunkKey(x, y, z));
	};
	for (const auto &kv : elements) root_element(kv.second);
	for (const Element &e : extra) root_element(e);
	for (const SeedCell &s : seeds) roots.push_back(ChunkKey(floordiv(s.x, CHUNK), floordiv(s.y, CHUNK), floordiv(s.z, CHUNK)));
	static const int NEAR[7][3] = {{0, 0, 0}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
	for (const ChunkKey &k : roots)
		for (const auto &d : NEAR) {
			const ChunkKey nk(k.x + d[0], k.y + d[1], k.z + d[2]);
			if (vol.bounded && !vol.in_bounds(nk.x, nk.y, nk.z)) continue;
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
	if (bounded) {
		if (!flat_fields) return;
		const int nx = size_[0], ny = size_[1];
		size_t n = flat_fields->active.size();
		for (size_t i = 0; i < n;) {
			const int idx = flat_fields->active[i];
			if (!flat_vox.empty() && holds_state(flat_vox[idx])) {
				i++;
				continue;
			}
			flat_fields->is_active[idx] = 0;
			flat_fields->active[i] = flat_fields->active[--n];
			flat_fields->dv[idx] = 0;
			const int x = idx % nx, y = (idx / nx) % ny, z = idx / (nx * ny);
			removing.erase(key(x, y, z));
		}
		flat_fields->active.resize(n);
		if (n == 0) flat_fields.reset();
		return;
	}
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
			removing.erase(key(kv.first.x * CHUNK + (idx & 15), kv.first.y * CHUNK + ((idx >> 4) & 15), kv.first.z * CHUNK + (idx >> 8)));
		}
		c.active.resize(n);
	}
}

void Sim::clear_landed() {
	for (auto it = removing.begin(); it != removing.end();) {
		const int x = (int)(it->first & 0x1fffff) - (1 << 20);
		const int y = (int)((it->first >> 21) & 0x1fffff) - (1 << 20);
		const int z = (int)((it->first >> 42) & 0x1fffff) - (1 << 20);
		const Voxel v = voxel_at(x, y, z);
		// The caller has applied the change when the voxel is gone (REMOVE) or holds the target material.
		if (!holds_state(v) || (it->second != REMOVE && material_of(v) == it->second)) it = removing.erase(it);
		else ++it;
	}
}

void Sim::apply_seeds() {
	for (const SeedCell &s : seeds) {
		if (!holds_state(voxel_at(s.x, s.y, s.z))) continue; // a seed on air is ignored
		if (removing.count(key(s.x, s.y, s.z))) continue; // the cell is already on its way out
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
	each_stored([&](int x, int y, int z, const float *) {
		if (in_zone(x, y, z)) n++;
	});
	if (n <= world.cell_cap) return;
	std::vector<std::pair<float, uint64_t>> rank;
	rank.reserve(n);
	each_stored([&](int x, int y, int z, const float *) {
		if (in_zone(x, y, z)) rank.push_back({dist(x, y, z), key(x, y, z)});
	});
	std::nth_element(rank.begin(), rank.begin() + world.cell_cap, rank.end());
	for (size_t i = world.cell_cap; i < rank.size(); i++) skipped.insert(rank[i].second);
}

void Sim::step_elements(const Volume *vol, float dt, const std::vector<Element> &extra) {
	for (const Element &e : extra) write_element(vol, e, dt); // this tick only: no id, no life
	for (auto it = elements.begin(); it != elements.end();) {
		write_element(vol, it->second, dt);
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

void Sim::write_element(const Volume *vol, const Element &e, float dt) {
	if (!zones || zones->empty()) return;
	const Vec3 c = e.center;
	const float *B = e.basis;
	int u_lo[3], u_hi[3];
	element_bounds(e, u_lo, u_hi);
	int lo[3] = {u_lo[0], u_lo[1], u_lo[2]};
	int hi[3] = {u_hi[0], u_hi[1], u_hi[2]};
	const bool has_bounds = bounded || (vol && vol->bounded);
	if (bounded) {
		for (int i = 0; i < 3; i++) {
			lo[i] = std::max(lo[i], 0);
			hi[i] = std::min(hi[i], size_[i] - 1);
		}
	} else if (vol) {
		clamp_to_volume(*vol, lo, hi);
	}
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
	const int cx = (int)std::floor(c.x / cell), cy = (int)std::floor(c.y / cell), cz = (int)std::floor(c.z / cell);
	if (has_bounds) {
		const bool in_b = bounded ? in_grid(cx, cy, cz) : cell_in_volume(*vol, cx, cy, cz);
		if (!in_b) return;
		// Clamping may hide a covered cell centre outside the volume; check the clipped region before falling back.
		const bool clipped = lo[0] != u_lo[0] || hi[0] != u_hi[0] || lo[1] != u_lo[1] || hi[1] != u_hi[1] || lo[2] != u_lo[2] || hi[2] != u_hi[2];
		if (clipped) {
			for (int z = u_lo[2]; z <= u_hi[2]; z++)
				for (int y = u_lo[1]; y <= u_hi[1]; y++)
					for (int x = u_lo[0]; x <= u_hi[0]; x++) {
						if (x >= lo[0] && x <= hi[0] && y >= lo[1] && y <= hi[1] && z >= lo[2] && z <= hi[2]) continue;
						if (shape_sdf(e.shape, Vec3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell), c, e.half, B) < 0)
							return;
					}
		}
	}
	if (in_zone(cx, cy, cz)) write(cx, cy, cz);
}

void Sim::settle() {
	if (bounded) {
		if (!flat_fields) return;
		size_t n = flat_fields->active.size();
		for (size_t i = 0; i < n;) {
			const int idx = flat_fields->active[i];
			bool rest = true;
			const float *v = &flat_fields->v[(size_t)idx * FIELD_COUNT];
			for (int f = 0; f < FIELD_COUNT && rest; f++) rest = std::fabs(v[f]) < FIELDS[f]->epsilon;
			if (!rest) {
				i++;
				continue;
			}
			flat_fields->is_active[idx] = 0;
			flat_fields->active[i] = flat_fields->active[--n];
			flat_fields->dv[idx] = 0;
		}
		flat_fields->active.resize(n);
		if (n == 0) flat_fields.reset(); // nothing active: fields, dv, active list all freed
		return;
	}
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

void Sim::finish_begin(const Volume *vol, float dt, const std::vector<Element> &extra) {
	drop_air();
	clear_landed();
	apply_seeds();
	cap_cells(); // after the seeds: a seed can push the active count over the cap
	step_elements(vol, dt, extra);
}

void Sim::begin(const Volume &vol, const std::vector<Zone> &z, const std::vector<Element> &extra, float dt) {
	zones = &z;
	copy_voxels(vol, extra);
	finish_begin(&vol, dt, extra);
}

void Sim::begin(const std::vector<Zone> &z, const std::vector<Element> &extra, float dt) {
	zones = &z;
	finish_begin(nullptr, dt, extra);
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
