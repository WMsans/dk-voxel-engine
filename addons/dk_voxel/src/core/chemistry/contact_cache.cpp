#include "core/chemistry/contact_cache.h"

#include "core/voxel_volume.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace dkv::chem {

namespace {

Pose inv_compose(const Pose &a, const Pose &b) {
	Pose r;
	r.t = a.from(b.t);
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++)
			r.b[i * 3 + j] = a.b[0 * 3 + i] * b.b[0 * 3 + j] + a.b[1 * 3 + i] * b.b[1 * 3 + j] + a.b[2 * 3 + i] * b.b[2 * 3 + j];
	return r;
}

bool valid_aabb(const Aabb &a) {
	return a.lo.x <= a.hi.x && a.lo.y <= a.hi.y && a.lo.z <= a.hi.z;
}

bool aabb_overlap(const Aabb &a, const Aabb &b) {
	return a.lo.x <= b.hi.x && b.lo.x <= a.hi.x && a.lo.y <= b.hi.y && b.lo.y <= a.hi.y && a.lo.z <= b.hi.z &&
			b.lo.z <= a.hi.z;
}

uint32_t hash_cell(int cx, int cy, int cz) {
	uint64_t h = (uint32_t)cx * 0x9e3779b97f4a7c15ull ^ (uint32_t)cy * 0xc2b2ae3d27d4eb4full ^ (uint32_t)cz * 0x165667b19e3779f9ull;
	h ^= h >> 29;
	h *= 0xbf58476d1ce4e5b9ull;
	h ^= h >> 32;
	return (uint32_t)h;
}

bool in_box(Vec3 p, Vec3 lo, Vec3 hi) {
	return p.x >= lo.x && p.x <= hi.x && p.y >= lo.y && p.y <= hi.y && p.z >= lo.z && p.z <= hi.z;
}

void target_box(const ContactBody &T, Vec3 &lo, Vec3 &hi) {
	const float pad = (T.is_terrain ? 3.0f : 2.0f) * T.cell;
	lo = Vec3(T.world_lo.x - pad, T.world_lo.y - pad, T.world_lo.z - pad);
	hi = Vec3(T.world_hi.x + pad, T.world_hi.y + pad, T.world_hi.z + pad);
}

struct GridView {
	bool is_terrain = false;
	const Voxel *vox = nullptr;
	int size[3] = {0, 0, 0};
	TerrainChunkCache *terrain = nullptr;
	float cell = 0.5f;

	Voxel get(int x, int y, int z) const {
		if (is_terrain) return terrain ? terrain->get(x, y, z) : Voxel{};
		if (!vox || (unsigned)x >= (unsigned)size[0] || (unsigned)y >= (unsigned)size[1] || (unsigned)z >= (unsigned)size[2])
			return Voxel{};
		return vox[(size_t)x + (size_t)size[0] * ((size_t)y + (size_t)size[1] * (size_t)z)];
	}

	float density(Vec3 p) const {
		const float gx = p.x / cell, gy = p.y / cell, gz = p.z / cell;
		const int x = (int)std::floor(gx), y = (int)std::floor(gy), z = (int)std::floor(gz);
		const float fx = gx - x, fy = gy - y, fz = gz - z;
		float sum = 0.0f;
		for (int c = 0; c < 8; c++)
			sum += (c & 1 ? fx : 1.0f - fx) * (c & 2 ? fy : 1.0f - fy) * (c & 4 ? fz : 1.0f - fz) *
					get(x + (c & 1), y + ((c >> 1) & 1), z + (c >> 2)).d;
		return sum;
	}
};

bool probe_view(const GridView &a, const Pose &pa, int x, int y, int z, const GridView &b, const Pose &pb, int out[3]) {
	const float cell = a.cell, d0 = a.get(x, y, z).d;
	if (d0 < 128) return false;
	for (int ax = 0; ax < 3; ax++)
		for (int side = 0; side < 2; side++) {
			const int d[3] = {ax == 0 ? (side ? -1 : 1) : 0, ax == 1 ? (side ? -1 : 1) : 0, ax == 2 ? (side ? -1 : 1) : 0};
			const float d1 = a.get(x + d[0], y + d[1], z + d[2]).d;
			if (d1 >= 128) continue;
			float t = d0 > d1 ? (d0 - 127.5f) / (d0 - d1) : 0.0f;
			t += 0.25f;
			const Vec3 p = pa.to(Vec3((x + d[0] * t) * cell, (y + d[1] * t) * cell, (z + d[2] * t) * cell));
			const Vec3 q = pb.from(p);
			if (b.density(q) < 127.5f) continue;
			const int bx = (int)std::floor(q.x / b.cell), by = (int)std::floor(q.y / b.cell), bz = (int)std::floor(q.z / b.cell);
			int best = 0;
			float bd = -1.0f;
			for (int c = 0; c < 8; c++) {
				const float v = b.get(bx + (c & 1), by + ((c >> 1) & 1), bz + ((c >> 2) & 1)).d;
				if (v > bd) {
					bd = v;
					best = c;
				}
			}
			out[0] = bx + (best & 1);
			out[1] = by + ((best >> 1) & 1);
			out[2] = bz + ((best >> 2) & 1);
			return true;
		}
	return false;
}

void box_to_cells(const ContactBody &S, Vec3 wlo, Vec3 whi, int lo[3], int hi[3]) {
	if (wlo.x > whi.x || wlo.y > whi.y || wlo.z > whi.z) {
		lo[0] = lo[1] = lo[2] = 0;
		hi[0] = hi[1] = hi[2] = -1;
		return;
	}
	Vec3 llo(std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
	Vec3 lhi(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
	for (int c = 0; c < 8; c++) {
		const Vec3 wp((c & 1) ? whi.x : wlo.x, (c & 2) ? whi.y : wlo.y, (c & 4) ? whi.z : wlo.z);
		const Vec3 lp = S.vp.from(wp);
		llo = Vec3(std::min(llo.x, lp.x), std::min(llo.y, lp.y), std::min(llo.z, lp.z));
		lhi = Vec3(std::max(lhi.x, lp.x), std::max(lhi.y, lp.y), std::max(lhi.z, lp.z));
	}
	for (int a = 0; a < 3; a++) {
		lo[a] = (int)std::floor(llo[a] / S.cell) - 1;
		hi[a] = (int)std::ceil(lhi[a] / S.cell) + 1;
	}
	if (!S.is_terrain) {
		for (int a = 0; a < 3; a++) {
			lo[a] = std::max(lo[a], 0);
			hi[a] = std::min(hi[a], S.size[a] - 1);
		}
	} else if (S.terrain && S.terrain->vol && S.terrain->vol->bounded) {
		const Volume &v = *S.terrain->vol;
		for (int a = 0; a < 3; a++) {
			lo[a] = std::max(lo[a], v.bmin[a] * CHUNK);
			hi[a] = std::min(hi[a], v.bmax[a] * CHUNK - 1);
		}
	}
}

void scan_side(const ContactBody &S, const GridView &sv, const ContactBody &T, const GridView &tv, Vec3 tlo, Vec3 thi,
		bool s_is_a, std::vector<ContactEntry> &raw) {
	if (S.is_terrain && (!S.terrain || !S.terrain->vol)) return;
	if (!S.is_terrain && !sv.vox) return;
	int lo[3], hi[3];
	box_to_cells(S, tlo, thi, lo, hi);
	if (lo[0] > hi[0] || lo[1] > hi[1] || lo[2] > hi[2]) return;
	for (int z = lo[2]; z <= hi[2]; z++)
		for (int y = lo[1]; y <= hi[1]; y++)
			for (int x = lo[0]; x <= hi[0]; x++) {
				if (sv.get(x, y, z).d < 128) continue;
				if (!in_box(S.vp.to(Vec3(x * S.cell, y * S.cell, z * S.cell)), tlo, thi)) continue;
				int out[3];
				if (!probe_view(sv, S.vp, x, y, z, tv, T.vp, out)) continue;
				ContactEntry e = s_is_a ? ContactEntry{{x, y, z}, {out[0], out[1], out[2]}, 1}
										: ContactEntry{{out[0], out[1], out[2]}, {x, y, z}, 2};
				raw.push_back(e);
			}
}

} // namespace

float pair_drift(const Pose &built, const Pose &now, Vec3 lo, Vec3 hi) {
	if (lo.x > hi.x || lo.y > hi.y || lo.z > hi.z) return 0.0f;
	float max_d2 = 0.0f;
	for (int c = 0; c < 8; c++) {
		const Vec3 p((c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z);
		const Vec3 d = now.to(p) - built.to(p);
		const float d2 = d.dot(d);
		if (d2 > max_d2) max_d2 = d2;
	}
	return std::sqrt(max_d2);
}

void TerrainChunkCache::begin_tick(const Volume &v) {
	if (vol != &v) chunks.clear();
	vol = &v;
	++tick;
	if (chunks.size() > 512) {
		for (auto it = chunks.begin(); it != chunks.end();) {
			if (it->second->tick + 16 < tick) it = chunks.erase(it);
			else ++it;
		}
	}
}

static bool in_cache_bounds(const Volume *vol, int x, int y, int z) {
	if (!vol) return false;
	if (vol->bounded && ((unsigned)(x - 1 - vol->bmin[0] * CHUNK) >= (unsigned)((vol->bmax[0] - vol->bmin[0]) * CHUNK - 1) ||
			(unsigned)(y - 1 - vol->bmin[1] * CHUNK) >= (unsigned)((vol->bmax[1] - vol->bmin[1]) * CHUNK - 1) ||
			(unsigned)(z - 1 - vol->bmin[2] * CHUNK) >= (unsigned)((vol->bmax[2] - vol->bmin[2]) * CHUNK - 1)))
		return false;
	return true;
}

Voxel TerrainChunkCache::get(int x, int y, int z) {
	if (!in_cache_bounds(vol, x, y, z)) return Voxel{};
	const ChunkKey k(floordiv(x, CHUNK), floordiv(y, CHUNK), floordiv(z, CHUNK));
	Entry &e = chunk(k);
	if (!e.has) return Voxel{};
	return e.vox[(x & 15) + CHUNK * ((y & 15) + CHUNK * (z & 15))];
}

TerrainChunkCache::Entry &TerrainChunkCache::chunk(const ChunkKey &k) {
	std::unique_ptr<Entry> &p = chunks[k];
	const bool fresh = !p;
	if (fresh) p = std::make_unique<Entry>();
	Entry &e = *p;
	if (e.tick == tick) return e;
	e.tick = tick;
	const uint64_t stamp = vol->chunk_stamp(k.x, k.y, k.z); // before the copy: a change in between is seen next tick
	if (!fresh && e.has && stamp == e.stamp) return e;
	e.stamp = stamp;
	e.has = vol->copy_chunk(k.x, k.y, k.z, e.vox);
	for (int a = 0; a < 3; a++) {
		e.lo[a] = CHUNK;
		e.hi[a] = -1;
	}
	if (!e.has) return e;
	for (int i = 0; i < CHUNK * CHUNK * CHUNK; i++) {
		if (e.vox[i].d < 128) continue;
		const int c[3] = {i & 15, (i >> 4) & 15, i >> 8};
		for (int a = 0; a < 3; a++) {
			e.lo[a] = std::min(e.lo[a], c[a]);
			e.hi[a] = std::max(e.hi[a], c[a]);
		}
	}
	return e;
}

bool TerrainChunkCache::solid_in(const int lo[3], const int hi[3]) {
	if (!vol) return false;
	for (int cz = floordiv(lo[2], CHUNK); cz <= floordiv(hi[2], CHUNK); cz++)
		for (int cy = floordiv(lo[1], CHUNK); cy <= floordiv(hi[1], CHUNK); cy++)
			for (int cx = floordiv(lo[0], CHUNK); cx <= floordiv(hi[0], CHUNK); cx++) {
				if (vol->bounded && !vol->in_bounds(cx, cy, cz)) continue;
				const Entry &e = chunk(ChunkKey(cx, cy, cz));
				if (!e.has || e.hi[0] < 0) continue;
				const int o[3] = {cx * CHUNK, cy * CHUNK, cz * CHUNK};
				bool hit = true;
				for (int a = 0; a < 3; a++) hit = hit && o[a] + e.lo[a] <= hi[a] && o[a] + e.hi[a] >= lo[a];
				if (hit) return true;
			}
	return false;
}

void ContactCache::begin_tick() {
	++tick_;
	if (records_.empty()) return;
	for (auto it = records_.begin(); it != records_.end();) {
		if (tick_ - it->second.last_used >= UNUSED_TTL) it = records_.erase(it);
		else ++it;
	}
}

void ContactCache::drop(int body) {
	for (auto it = records_.begin(); it != records_.end();) {
		if ((!it->first.a_terrain && it->first.a == body) || it->first.b == body) it = records_.erase(it);
		else ++it;
	}
}

const std::vector<ContactEntry> *ContactCache::find(const ContactBody &a, const ContactBody &b) {
	const PairId key{a.id, b.id, a.is_terrain};
	const Pose rel_now = inv_compose(a.vp, b.vp);
	auto it = records_.find(key);
	if (it != records_.end()) {
		Record &r = it->second;
		bool valid = r.ver_b == b.version;
		if (valid) {
			if (a.is_terrain) {
				const Volume *vol = a.terrain ? a.terrain->vol : nullptr;
				if (!vol) {
					valid = false;
				} else {
					for (const ChunkStamp &cs : r.terrain_stamps) {
						if (vol->chunk_stamp(cs.key.x, cs.key.y, cs.key.z) != cs.stamp) {
							valid = false;
							break;
						}
					}
				}
			} else {
				valid = r.ver_a == a.version;
			}
		}
		if (valid && pair_drift(r.rel_built, rel_now, r.drift_lo, r.drift_hi) <= 0.005f) {
			r.last_used = tick_;
			return &r.entries;
		}
	}
	return nullptr;
}

const std::vector<ContactEntry> &ContactCache::list(const ContactBody &a, const ContactBody &b) {
	if (const std::vector<ContactEntry> *l = find(a, b)) return *l;
	const PairId key{a.id, b.id, a.is_terrain};
	Record &rec = records_[key];
	rec.entries.clear();
	rec.terrain_stamps.clear();
	++builds_;

	GridView av{a.is_terrain, a.vox, {a.size[0], a.size[1], a.size[2]}, a.terrain, a.cell};
	GridView bv{b.is_terrain, b.vox, {b.size[0], b.size[1], b.size[2]}, b.terrain, b.cell};
	if (!av.is_terrain && !av.vox && a.prepare) a.prepare(a.ctx, av.vox, av.size);
	if (!bv.is_terrain && !bv.vox && b.prepare) b.prepare(b.ctx, bv.vox, bv.size);

	Vec3 alo, ahi, blo, bhi;
	target_box(a, alo, ahi);
	target_box(b, blo, bhi);

	std::vector<ContactEntry> raw;
	scan_side(a, av, b, bv, blo, bhi, true, raw);
	scan_side(b, bv, a, av, alo, ahi, false, raw);

	std::sort(raw.begin(), raw.end(), [](const ContactEntry &p, const ContactEntry &q) {
		for (int i = 0; i < 3; i++) if (p.a[i] != q.a[i]) return p.a[i] < q.a[i];
		for (int i = 0; i < 3; i++) if (p.b[i] != q.b[i]) return p.b[i] < q.b[i];
		return p.probe < q.probe;
	});
	for (const ContactEntry &e : raw) {
		if (!rec.entries.empty()) {
			ContactEntry &last = rec.entries.back();
			if (last.a[0] == e.a[0] && last.a[1] == e.a[1] && last.a[2] == e.a[2] &&
					last.b[0] == e.b[0] && last.b[1] == e.b[1] && last.b[2] == e.b[2]) {
				last.probe |= e.probe;
				continue;
			}
		}
		rec.entries.push_back(e);
		rec.entries.back().mat_a = mat_of(av.get(e.a[0], e.a[1], e.a[2]));
		rec.entries.back().mat_b = mat_of(bv.get(e.b[0], e.b[1], e.b[2]));
	}

	rec.rel_built = inv_compose(a.vp, b.vp);
	rec.drift_lo = b.local_lo;
	rec.drift_hi = b.local_hi;
	rec.ver_a = a.version;
	rec.ver_b = b.version;
	rec.last_used = tick_;

	if (a.is_terrain && a.terrain && a.terrain->vol) {
		const Volume &vol = *a.terrain->vol;
		const float pad = 3.0f * b.cell;
		const Vec3 tlo = b.world_lo - Vec3(pad, pad, pad);
		const Vec3 thi = b.world_hi + Vec3(pad, pad, pad);
		if (tlo.x <= thi.x && tlo.y <= thi.y && tlo.z <= thi.z) {
			int cx0 = floordiv((int)std::floor(tlo.x / vol.cell), CHUNK);
			int cy0 = floordiv((int)std::floor(tlo.y / vol.cell), CHUNK);
			int cz0 = floordiv((int)std::floor(tlo.z / vol.cell), CHUNK);
			int cx1 = floordiv((int)std::ceil(thi.x / vol.cell), CHUNK);
			int cy1 = floordiv((int)std::ceil(thi.y / vol.cell), CHUNK);
			int cz1 = floordiv((int)std::ceil(thi.z / vol.cell), CHUNK);
			if (vol.bounded) {
				cx0 = std::max(cx0, vol.bmin[0]); cx1 = std::min(cx1, vol.bmax[0] - 1);
				cy0 = std::max(cy0, vol.bmin[1]); cy1 = std::min(cy1, vol.bmax[1] - 1);
				cz0 = std::max(cz0, vol.bmin[2]); cz1 = std::min(cz1, vol.bmax[2] - 1);
			}
			for (int cz = cz0; cz <= cz1; cz++)
				for (int cy = cy0; cy <= cy1; cy++)
					for (int cx = cx0; cx <= cx1; cx++) {
						const ChunkKey ck(cx, cy, cz);
						rec.terrain_stamps.push_back({ck, vol.chunk_stamp(cx, cy, cz)});
					}
		}
	}

	return rec.entries;
}

std::vector<std::pair<int, int>> BoxGrid::pairs(const std::vector<Aabb> &boxes) {
	std::vector<std::pair<int, int>> out;
	const int n = (int)boxes.size();
	if (n < 2) return out;

	std::vector<float> extents;
	extents.reserve(n);
	cell_boxes_.assign(n, CellBox{});
	oversized_.clear();

	for (int i = 0; i < n; i++) {
		if (!valid_aabb(boxes[i])) continue;
		cell_boxes_[i].valid = true;
		const Vec3 d = boxes[i].hi - boxes[i].lo;
		extents.push_back(std::max(d.x, std::max(d.y, d.z)));
	}
	if (extents.size() < 2) return out;

	const size_t mid = extents.size() / 2;
	std::nth_element(extents.begin(), extents.begin() + mid, extents.end());
	const float cell_size = std::max(1e-2f, extents[mid] * 2.0f);
	const float inv_s = 1.0f / cell_size;

	size_t total_entries = 0;
	for (int i = 0; i < n; i++) {
		CellBox &cb = cell_boxes_[i];
		if (!cb.valid) continue;
		const Aabb &b = boxes[i];
		const Vec3 d = b.hi - b.lo;
		if (!std::isfinite(b.lo.x) || !std::isfinite(b.hi.x) || !std::isfinite(b.lo.y) || !std::isfinite(b.hi.y) ||
				!std::isfinite(b.lo.z) || !std::isfinite(b.hi.z) || d.x * inv_s > 64.0f || d.y * inv_s > 64.0f ||
				d.z * inv_s > 64.0f || std::fabs(b.lo.x * inv_s) > 1e7f || std::fabs(b.hi.x * inv_s) > 1e7f ||
				std::fabs(b.lo.y * inv_s) > 1e7f || std::fabs(b.hi.y * inv_s) > 1e7f ||
				std::fabs(b.lo.z * inv_s) > 1e7f || std::fabs(b.hi.z * inv_s) > 1e7f) {
			oversized_.push_back(i);
			continue;
		}
		cb.cx0 = (int)std::floor(b.lo.x * inv_s);
		cb.cy0 = (int)std::floor(b.lo.y * inv_s);
		cb.cz0 = (int)std::floor(b.lo.z * inv_s);
		cb.cx1 = (int)std::floor(b.hi.x * inv_s);
		cb.cy1 = (int)std::floor(b.hi.y * inv_s);
		cb.cz1 = (int)std::floor(b.hi.z * inv_s);
		const int64_t nx = (int64_t)cb.cx1 - cb.cx0 + 1;
		const int64_t ny = (int64_t)cb.cy1 - cb.cy0 + 1;
		const int64_t nz = (int64_t)cb.cz1 - cb.cz0 + 1;
		if (nx <= 0 || ny <= 0 || nz <= 0 || nx > 64 || ny > 64 || nz > 64 || nx * ny * nz > 64) {
			oversized_.push_back(i);
			continue;
		}
		cb.in_grid = true;
		total_entries += (size_t)(nx * ny * nz);
	}

	if (total_entries > 0) {
		size_t buckets = 256;
		const size_t target = std::min<size_t>(1u << 20, total_entries * 2);
		while (buckets < target) buckets <<= 1;
		const uint32_t mask = (uint32_t)(buckets - 1);

		head_.assign(buckets, -1);
		item_.clear();
		next_.clear();
		item_.reserve(total_entries);
		next_.reserve(total_entries);

		for (int i = 0; i < n; i++) {
			const CellBox &cb = cell_boxes_[i];
			if (!cb.in_grid) continue;
			for (int cz = cb.cz0; cz <= cb.cz1; cz++)
				for (int cy = cb.cy0; cy <= cb.cy1; cy++)
					for (int cx = cb.cx0; cx <= cb.cx1; cx++) {
						const uint32_t bkt = hash_cell(cx, cy, cz) & mask;
						const int idx = (int)item_.size();
						item_.push_back(i);
						next_.push_back(head_[bkt]);
						head_[bkt] = idx;
					}
		}

		if ((int)stamp_.size() < n) stamp_.assign(n, 0);
		for (int i = 0; i < n; i++) {
			const CellBox &cb = cell_boxes_[i];
			if (!cb.in_grid) continue;
			if (++cur_stamp_ == 0) {
				std::fill(stamp_.begin(), stamp_.end(), 0);
				cur_stamp_ = 1;
			}
			for (int cz = cb.cz0; cz <= cb.cz1; cz++)
				for (int cy = cb.cy0; cy <= cb.cy1; cy++)
					for (int cx = cb.cx0; cx <= cb.cx1; cx++) {
						const uint32_t bkt = hash_cell(cx, cy, cz) & mask;
						for (int e = head_[bkt]; e >= 0; e = next_[e]) {
							const int j = item_[e];
							if (j <= i || stamp_[j] == cur_stamp_) continue;
							stamp_[j] = cur_stamp_;
							if (aabb_overlap(boxes[i], boxes[j])) out.emplace_back(i, j);
						}
					}
		}
	}

	for (int i : oversized_) {
		for (int j = 0; j < n; j++) {
			if (j == i || !cell_boxes_[j].valid) continue;
			if (!cell_boxes_[j].in_grid && j < i) continue; // both oversized: emit once
			if (aabb_overlap(boxes[i], boxes[j])) out.emplace_back(std::min(i, j), std::max(i, j));
		}
	}

	std::sort(out.begin(), out.end());
	return out;
}

} // namespace dkv::chem
