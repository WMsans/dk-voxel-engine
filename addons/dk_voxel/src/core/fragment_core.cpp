#include "fragment_core.h"

#include <algorithm>
#include <cmath>

namespace dkv {

namespace {

const float ID[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
const int N6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
const int N26[26][3] = {
		{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1},
		{1, 1, 0}, {1, -1, 0}, {-1, 1, 0}, {-1, -1, 0}, {1, 0, 1}, {1, 0, -1}, {-1, 0, 1}, {-1, 0, -1},
		{0, 1, 1}, {0, 1, -1}, {0, -1, 1}, {0, -1, -1},
		{1, 1, 1}, {1, 1, -1}, {1, -1, 1}, {1, -1, -1}, {-1, 1, 1}, {-1, 1, -1}, {-1, -1, 1}, {-1, -1, -1}};

inline int idx(int x, int y, int z, int nx, int ny) { return x + nx * (y + ny * z); }

// The grid value of a voxel: the density band is +-1 cell, as in the shipped SDF grids. A sample just under
// the iso (124..127) would round to 128 and turn solid, so it goes one step further out instead.
inline int8_t sd_of(const Voxel &v) {
	int k = (int)std::lround((127.5f - v.d) / 127.5f * SdfGrid::SD_SCALE);
	if (v.d < 128 && k <= 0) k = 1;
	return (int8_t)std::clamp(k, -127, 127);
}

// Copies every sample of a bounded volume out, index x + nx * (y + ny * z).
// shortcut: assumes bmin = 0, as every volume build() makes; index from bmin if a fragment is ever moved.
void read_samples(const Volume &v, std::vector<Voxel> &out) {
	const int nx = (v.bmax[0] - v.bmin[0]) * CHUNK, ny = (v.bmax[1] - v.bmin[1]) * CHUNK;
	out.assign((size_t)nx * ny * (v.bmax[2] - v.bmin[2]) * CHUNK, Voxel{});
	Voxel buf[CHUNK * CHUNK * CHUNK];
	for (int z = v.bmin[2]; z < v.bmax[2]; z++)
		for (int y = v.bmin[1]; y < v.bmax[1]; y++)
			for (int x = v.bmin[0]; x < v.bmax[0]; x++) {
				if (!v.copy_chunk(x, y, z, buf)) continue;
				for (int vz = 0; vz < CHUNK; vz++)
					for (int vy = 0; vy < CHUNK; vy++)
						for (int vx = 0; vx < CHUNK; vx++)
							out[idx(x * CHUNK + vx, y * CHUNK + vy, z * CHUNK + vz, nx, ny)] = buf[vx + CHUNK * (vy + CHUNK * vz)];
			}
}

} // namespace

std::vector<std::array<int, 3>> connected_cells(const Volume &v, int x, int y, int z, float radius) {
	std::vector<std::array<int, 3>> out;
	const Voxel first = v.get(x, y, z);
	if (first.d < 128) return out;
	const int r = (int)std::ceil(radius), w = 2 * r + 1;
	std::vector<uint8_t> seen((size_t)w * w * w, 0);
	out.push_back({x, y, z});
	seen[idx(r, r, r, w, w)] = 1;
	for (size_t i = 0; i < out.size(); i++) {
		const std::array<int, 3> c = out[i];
		for (const auto &d : N6) {
			const int q[3] = {c[0] + d[0], c[1] + d[1], c[2] + d[2]};
			const int o[3] = {q[0] - x, q[1] - y, q[2] - z};
			if (o[0] * o[0] + o[1] * o[1] + o[2] * o[2] > radius * radius) continue;
			uint8_t &s = seen[idx(o[0] + r, o[1] + r, o[2] + r, w, w)];
			if (s) continue;
			s = 1;
			const Voxel n = v.get(q[0], q[1], q[2]);
			if (n.d >= 128 && mat_of(n) == mat_of(first)) out.push_back({q[0], q[1], q[2]});
		}
	}
	return out;
}

bool nearest_cell(const Volume &v, Vec3 p, const bool want[256], int out[3]) {
	float best = 3e38f;
	const int c[3] = {(int)std::lround(p.x / v.cell), (int)std::lround(p.y / v.cell), (int)std::lround(p.z / v.cell)};
	for (int z = c[2] - 2; z <= c[2] + 2; z++)
		for (int y = c[1] - 2; y <= c[1] + 2; y++)
			for (int x = c[0] - 2; x <= c[0] + 2; x++) {
				const Voxel n = v.get(x, y, z);
				if (n.d < 128 || !want[mat_of(n)]) continue;
				const Vec3 d = Vec3(x * v.cell, y * v.cell, z * v.cell) - p;
				if (d.dot(d) >= best) continue;
				best = d.dot(d);
				out[0] = x, out[1] = y, out[2] = z;
			}
	return best < 3e38f;
}

FragmentCore::FragmentCore(int chunks_x, int chunks_y, int chunks_z, float cell) : vol(chunks_x, chunks_y, chunks_z, cell) {}

std::shared_ptr<FragmentCore> FragmentCore::build(const SdfGrid &g, Vec3 shift, const Volume &rules) {
	int lo[3] = {g.n[0], g.n[1], g.n[2]}, hi[3] = {-1, -1, -1};
	for (int z = 0; z < g.n[2]; z++)
		for (int y = 0; y < g.n[1]; y++)
			for (int x = 0; x < g.n[0]; x++)
				if (g.sd[idx(x, y, z, g.n[0], g.n[1])] <= 0) // 0 is density 128: solid
					for (int a = 0; a < 3; a++) {
						const int v[3] = {x, y, z};
						lo[a] = std::min(lo[a], v[a]);
						hi[a] = std::max(hi[a], v[a]);
					}
	if (hi[0] < lo[0]) lo[0] = lo[1] = lo[2] = hi[0] = hi[1] = hi[2] = 0; // no solid sample: one empty sample
	for (int a = 0; a < 3; a++) {
		lo[a] = std::max(0, lo[a] - 2); // the 2-sample margin the mesher reads
		hi[a] = std::min(g.n[a] - 1, hi[a] + 2);
	}

	SdfGrid at; // sample 0 on voxel 1: voxel 0 is the air border a bounded volume keeps
	at.cell = g.cell;
	for (int a = 0; a < 3; a++) {
		at.n[a] = hi[a] - lo[a] + 1;
		at.origin[a] = g.cell;
	}
	const size_t total = (size_t)at.n[0] * at.n[1] * at.n[2];
	at.sd.resize(total);
	at.mat.resize(total);
	for (int z = 0; z < at.n[2]; z++)
		for (int y = 0; y < at.n[1]; y++)
			for (int x = 0; x < at.n[0]; x++) {
				const size_t k = idx(x, y, z, at.n[0], at.n[1]);
				const size_t src = idx(lo[0] + x, lo[1] + y, lo[2] + z, g.n[0], g.n[1]);
				at.sd[k] = g.sd[src];
				at.mat[k] = g.mat.empty() ? 0 : g.mat[src];
			}

	int nc[3];
	for (int a = 0; a < 3; a++) nc[a] = (at.n[a] + 3 + CHUNK - 1) / CHUNK;
	auto f = std::make_shared<FragmentCore>(nc[0], nc[1], nc[2], g.cell);
	for (int a = 0; a < 3; a++) f->origin[a] = g.origin[a] + (lo[a] - 1) * g.cell + shift[a];
	const Vec3 half(at.n[0] * g.cell * 0.5f, at.n[1] * g.cell * 0.5f, at.n[2] * g.cell * 0.5f);
	f->vol.edit(MESH, BUILD, Vec3(at.origin[0], at.origin[1], at.origin[2]) + half, half, ID, 0, 0, 1, false, &at);
	f->copy_rules(rules);
	f->rebuild_bounds();
	return f;
}

std::shared_ptr<FragmentCore> FragmentCore::make(const SdfGrid &g, Vec3 pivot, const Volume &rules) {
	return build(g, pivot * -1.0f, rules);
}

void FragmentCore::copy_rules(const Volume &v) {
	std::copy(v.hardness, v.hardness + 256, vol.hardness);
	std::copy(v.inner, v.inner + 256, vol.inner);
	vol.expose_inner = v.expose_inner;
}

Vec3 FragmentCore::sample_pos(int x, int y, int z) const {
	return origin + Vec3(x * vol.cell, y * vol.cell, z * vol.cell);
}

EditResult FragmentCore::dig(Shape s, Vec3 local_center, Vec3 half, const float basis[9], int power, bool sharp) {
	const EditResult r = vol.edit(s, ERASE, local_center - origin, half, basis, 0, power, 1, sharp);
	if (r.changed) rebuild_bounds();
	return r;
}

EditResult FragmentCore::apply(const std::vector<chem::CellChange> &changes) {
	const EditResult r = vol.apply_cells(changes);
	if (r.changed) rebuild_bounds();
	return r;
}

uint64_t FragmentCore::copy(std::vector<Voxel> &out, int size[3]) const {
	// Read the version before the voxels so a racing write invalidates this copy on the next tick.
	const Bounds cur = bounds();
	for (int a = 0; a < 3; a++) size[a] = std::max(0, cur.hi[a] + 1);
	if (size[0] == 0 || size[1] == 0 || size[2] == 0) {
		out.clear();
		return cur.version;
	}
	const int nx = size[0], ny = size[1], nz = size[2];
	out.assign((size_t)nx * ny * nz, Voxel{});
	Voxel buf[CHUNK * CHUNK * CHUNK];
	for (int cz = 0; cz * CHUNK < nz; cz++)
		for (int cy = 0; cy * CHUNK < ny; cy++)
			for (int cx = 0; cx * CHUNK < nx; cx++) {
				if (!vol.copy_chunk(cx, cy, cz, buf)) continue;
				const int x_end = std::min(CHUNK, nx - cx * CHUNK);
				const int y_end = std::min(CHUNK, ny - cy * CHUNK);
				const int z_end = std::min(CHUNK, nz - cz * CHUNK);
				for (int vz = 0; vz < z_end; vz++)
					for (int vy = 0; vy < y_end; vy++)
						for (int vx = 0; vx < x_end; vx++)
							out[idx(cx * CHUNK + vx, cy * CHUNK + vy, cz * CHUNK + vz, nx, ny)] =
									buf[vx + CHUNK * (vy + CHUNK * vz)];
			}
	return cur.version;
}

FragmentCore::Bounds FragmentCore::bounds() const {
	std::shared_lock lk(mtx);
	return b;
}

void FragmentCore::rebuild_bounds() {
	Bounds nb = {{0, 0, 0}, {-1, -1, -1}};
	std::vector<Voxel> s;
	read_samples(vol, s);
	const int nx = vol.bmax[0] * CHUNK, ny = vol.bmax[1] * CHUNK;
	for (int z = 0; z < vol.bmax[2] * CHUNK; z++)
		for (int y = 0; y < ny; y++)
			for (int x = 0; x < nx; x++)
				if (s[idx(x, y, z, nx, ny)].d >= 128)
					for (int a = 0; a < 3; a++) {
						const int v[3] = {x, y, z};
						nb.lo[a] = std::min(nb.lo[a], v[a]);
						nb.hi[a] = std::max(nb.hi[a], v[a]);
					}
	std::unique_lock lk(mtx);
	nb.version = b.version + 1;
	b = nb;
}

float FragmentCore::solid(Vec3 &center, float *per_material) const {
	const float voxel = vol.cell * vol.cell * vol.cell;
	std::vector<Voxel> s;
	read_samples(vol, s);
	const int nx = vol.bmax[0] * CHUNK, ny = vol.bmax[1] * CHUNK;
	float sum = 0;
	Vec3 moment;
	for (int z = 0; z < vol.bmax[2] * CHUNK; z++)
		for (int y = 0; y < ny; y++)
			for (int x = 0; x < nx; x++) {
				const Voxel &v = s[idx(x, y, z, nx, ny)];
				const float f = v.d / 255.0f;
				if (f <= 0) continue;
				sum += f;
				moment = moment + sample_pos(x, y, z) * f;
				if (per_material) per_material[mat_of(v)] += f * voxel;
			}
	if (sum > 0) center = moment * (1.0f / sum);
	return sum * voxel;
}

int FragmentCore::solid_cells() const {
	std::vector<Voxel> s;
	read_samples(vol, s);
	int n = 0;
	for (const Voxel &v : s) n += v.d >= 128;
	return n;
}

SdfGrid FragmentCore::grid() const {
	SdfGrid g;
	g.cell = vol.cell;
	for (int a = 0; a < 3; a++) {
		g.n[a] = vol.bmax[a] * CHUNK;
		g.origin[a] = origin[a];
	}
	const size_t total = (size_t)g.n[0] * g.n[1] * g.n[2];
	g.sd.resize(total);
	g.mat.resize(total);
	std::vector<Voxel> s;
	read_samples(vol, s);
	for (size_t k = 0; k < total; k++) {
		g.sd[k] = sd_of(s[k]);
		g.mat[k] = mat_of(s[k]);
	}
	return g;
}

void FragmentCore::samples(std::vector<Voxel> &out, int &nx, int &ny) const {
	read_samples(vol, out);
	nx = vol.bmax[0] * CHUNK;
	ny = vol.bmax[1] * CHUNK;
}

MeshData FragmentCore::mesh() const { // the volume's own samples: a rebuild through grid() would requantize a dig's densities
	MeshData out, m;
	for (int z = 0; z < vol.bmax[2]; z++)
		for (int y = 0; y < vol.bmax[1]; y++)
			for (int x = 0; x < vol.bmax[0]; x++) {
				if (!vol.mesh_chunk(x, y, z, 0, m)) continue;
				const int32_t base = (int32_t)(out.pos.size() / 3);
				const Vec3 o = vol.chunk_origin(x, y, z) + origin;
				for (size_t i = 0; i < m.pos.size(); i += 3) {
					out.pos.push_back(m.pos[i] + o.x);
					out.pos.push_back(m.pos[i + 1] + o.y);
					out.pos.push_back(m.pos[i + 2] + o.z);
				}
				out.nrm.insert(out.nrm.end(), m.nrm.begin(), m.nrm.end());
				out.col.insert(out.col.end(), m.col.begin(), m.col.end());
				for (int32_t i : m.idx) out.idx.push_back(base + i);
			}
	return out;
}

std::vector<LocalBox> FragmentCore::boxes() const {
	std::vector<Voxel> s;
	read_samples(vol, s);
	const int nx = vol.bmax[0] * CHUNK, ny = vol.bmax[1] * CHUNK, nz = vol.bmax[2] * CHUNK;
	const size_t n = s.size();
	std::vector<uint8_t> used(n, 0);
	auto solid = [&](int x, int y, int z) { return s[idx(x, y, z, nx, ny)].d >= 128; };
	auto free_cell = [&](int x, int y, int z) { return solid(x, y, z) && !used[idx(x, y, z, nx, ny)]; };
	std::vector<LocalBox> out;
	const float cell = vol.cell;
	for (int z = 0; z < nz; z++)
		for (int y = 0; y < ny; y++)
			for (int x = 0; x < nx; x++) {
				if (!free_cell(x, y, z)) continue;
				int x1 = x, y1 = y, z1 = z; // greedy: grow x, then y, then z
				while (x1 + 1 < nx && free_cell(x1 + 1, y, z)) x1++;
				for (bool grow = true; grow && y1 + 1 < ny;) {
					for (int i = x; i <= x1; i++)
						if (!free_cell(i, y1 + 1, z)) { grow = false; break; }
					if (grow) y1++;
				}
				for (bool grow = true; grow && z1 + 1 < nz;) {
					for (int j = y; j <= y1; j++)
						for (int i = x; i <= x1; i++)
							if (!free_cell(i, j, z1 + 1)) { grow = false; break; }
					if (grow) z1++;
				}
				for (int k = z; k <= z1; k++)
					for (int j = y; j <= y1; j++)
						for (int i = x; i <= x1; i++) used[idx(i, j, k, nx, ny)] = 1;
				LocalBox b;
				const int v[3] = {x, y, z}, w[3] = {x1, y1, z1};
				for (int a = 0; a < 3; a++) {
					// A face open to air everywhere goes where the surface is, so two pieces cut apart do not start out
					// overlapping; a face that meets another box keeps the half cell that joins them.
					auto reach = [&](int side) {
						const int u1 = (a + 1) % 3, u2 = (a + 2) % 3;
						float sum = 0;
						int count = 0;
						int q[3];
						q[a] = side > 0 ? w[a] : v[a];
						for (q[u1] = v[u1]; q[u1] <= w[u1]; q[u1]++)
							for (q[u2] = v[u2]; q[u2] <= w[u2]; q[u2]++) {
								int o[3] = {q[0], q[1], q[2]};
								o[a] += side;
								const float d0 = s[idx(q[0], q[1], q[2], nx, ny)].d;
								float d1 = 0;
								if (o[a] >= 0 && o[a] < (a == 0 ? nx : a == 1 ? ny : nz)) d1 = s[idx(o[0], o[1], o[2], nx, ny)].d;
								if (d1 >= 128) return 0.5f;
								sum += (d0 - 127.5f) / (d0 - d1);
								count++;
							}
						return sum / count;
					};
					float below = reach(-1), above = reach(1);
					const float thin = 0.5f - (w[a] - v[a] + below + above); // a sheet one sample thick stays a solid box
					if (thin > 0) {
						below += thin * 0.5f;
						above += thin * 0.5f;
					}
					b.min[a] = origin[a] + (v[a] - below) * cell;
					b.max[a] = origin[a] + (w[a] + above) * cell;
				}
				out.push_back(b);
			}
	return out;
}

bool FragmentCore::contact(const Pose &self, int x, int y, int z, const Volume &other, const Pose &op, int out[3]) const {
	return probe_contact(vol, self, x, y, z, other, op, out);
}

// Whether a surface sample of `a` meets solid in `b`. Samples outside [lo, hi] (metres in b's volume frame) are skipped:
// nothing there can reach.
static bool surface_meets(const FragmentCore &a, const Pose &pa, const Volume &b, const Pose &pb, const Vec3 *lo, const Vec3 *hi) {
	std::vector<Voxel> s;
	int n[3];
	a.copy(s, n);
	auto d_at = [&](int x, int y, int z) -> int {
		if (x < 0 || y < 0 || z < 0 || x >= n[0] || y >= n[1] || z >= n[2]) return 0;
		return s[idx(x, y, z, n[0], n[1])].d;
	};
	int out[3];
	for (int z = 0; z < n[2]; z++)
		for (int y = 0; y < n[1]; y++)
			for (int x = 0; x < n[0]; x++) {
				if (d_at(x, y, z) < 128) continue;
				if (lo) {
					const Vec3 q = pb.from(pa.to(Vec3(x * a.vol.cell, y * a.vol.cell, z * a.vol.cell)));
					if (q.x < lo->x || q.y < lo->y || q.z < lo->z || q.x > hi->x || q.y > hi->y || q.z > hi->z) continue;
				}
				bool surface = false;
				for (int k = 0; k < 6 && !surface; k++) surface = d_at(x + N6[k][0], y + N6[k][1], z + N6[k][2]) < 128;
				if (surface && probe_contact(a.vol, pa, x, y, z, b, pb, out)) return true;
			}
	return false;
}

bool FragmentCore::touch(const FragmentCore &a, const Pose &pa, const FragmentCore &b, const Pose &pb) {
	const Bounds bb = b.bounds();
	if (bb.hi[0] < bb.lo[0]) return false;
	const float c = b.vol.cell, pad = 2 * c; // probe_contact reaches 1.25 cells
	const Vec3 lo(bb.lo[0] * c - pad, bb.lo[1] * c - pad, bb.lo[2] * c - pad), hi(bb.hi[0] * c + pad, bb.hi[1] * c + pad, bb.hi[2] * c + pad);
	return surface_meets(a, pa, b.vol, pb, &lo, &hi);
}

bool FragmentCore::touch_volume(const FragmentCore &a, const Pose &pa, const Volume &v) {
	return surface_meets(a, pa, v, Pose{}, nullptr, nullptr);
}

FragmentCore::Split FragmentCore::split() {
	Split sp;
	std::vector<Voxel> s;
	read_samples(vol, s);
	const int nx = vol.bmax[0] * CHUNK, ny = vol.bmax[1] * CHUNK, nz = vol.bmax[2] * CHUNK;
	const size_t n = s.size();
	const float cell = vol.cell, voxel = cell * cell * cell;

	// 6-connected components of the solid samples: a crack the flood cannot cross is a break.
	std::vector<int> lab(n, -1);
	std::vector<std::vector<int>> cells;
	std::vector<int> stack;
	for (size_t i = 0; i < n; i++) {
		if (s[i].d < 128 || lab[i] >= 0) continue;
		const int id = (int)cells.size();
		cells.push_back({});
		lab[i] = id;
		stack.push_back((int)i);
		while (!stack.empty()) {
			const int k = stack.back();
			stack.pop_back();
			cells[id].push_back(k);
			const int x = k % nx, y = (k / nx) % ny, z = k / (nx * ny);
			for (int a = 0; a < 6; a++) {
				const int qx = x + N6[a][0], qy = y + N6[a][1], qz = z + N6[a][2];
				if (qx < 0 || qx >= nx || qy < 0 || qy >= ny || qz < 0 || qz >= nz) continue;
				const int kk = idx(qx, qy, qz, nx, ny);
				if (s[kk].d < 128 || lab[kk] >= 0) continue;
				lab[kk] = id;
				stack.push_back(kk);
			}
		}
	}
	if (cells.size() < 2) return sp; // uncut: the whole fragment is the parent

	int keep = 0; // the largest component stays; the rest break off
	for (size_t c = 1; c < cells.size(); c++)
		if (cells[c].size() > cells[keep].size()) keep = (int)c;

	std::vector<uint8_t> keep_mask(n, 0), cut(n, 0); // cut: samples the parent zeroes
	for (int k : cells[keep]) keep_mask[k] = 1;
	int sliver_count = 0;
	for (size_t c = 0; c < cells.size(); c++) {
		if ((int)c == keep) continue;
		const bool sliver = cells[c].size() < 8; // a sliver is fewer than 8 cells
		if (sliver) {
			// Past 256 slivers the overflow is counted in `removed` (no sliver entry).
			std::array<float, 256> &by_mat = sliver_count < 256 ? sp.slivers : sp.removed;
			sliver_count++;
			for (int k : cells[c]) by_mat[mat_of(s[k])] += voxel;
		}
		int lo[3] = {nx, ny, nz};
		std::vector<uint8_t> taken(n, 0);
		for (int k : cells[c]) {
			const int x = k % nx, y = (k / nx) % ny, z = k / (nx * ny);
			cut[k] = 1;
			if (sd_of(s[k]) <= 0) // build() crops to the samples it reads as solid
				for (int a = 0; a < 3; a++) {
					const int v[3] = {x, y, z};
					lo[a] = std::min(lo[a], v[a]);
				}
			taken[k] = 1;
		}
		if (sliver) continue;
		// A piece takes its own solid samples and the densities of the air samples 26-adjacent to them.
		SdfGrid pg;
		pg.cell = cell;
		for (int a = 0; a < 3; a++) {
			pg.n[a] = a == 0 ? nx : a == 1 ? ny : nz;
			pg.origin[a] = 0;
		}
		pg.sd.assign(n, 127);
		pg.mat.assign(n, 0);
		for (int k : cells[c]) {
			pg.sd[k] = sd_of(s[k]);
			pg.mat[k] = mat_of(s[k]);
		}
		for (int k : cells[c]) {
			const int x = k % nx, y = (k / nx) % ny, z = k / (nx * ny);
			for (int a = 0; a < 26; a++) {
				const int qx = x + N26[a][0], qy = y + N26[a][1], qz = z + N26[a][2];
				if (qx < 0 || qx >= nx || qy < 0 || qy >= ny || qz < 0 || qz >= nz) continue;
				const int kk = idx(qx, qy, qz, nx, ny);
				if (taken[kk] || s[kk].d >= 128) continue;
				taken[kk] = 1;
				pg.sd[kk] = sd_of(s[kk]);
				pg.mat[kk] = mat_of(s[kk]);
			}
		}
		std::array<int, 3> offset;
		for (int a = 0; a < 3; a++) offset[a] = std::max(0, lo[a] - 2) - 1; // build() crops to the same margin
		sp.pieces.push_back(build(pg, origin, vol));
		sp.offsets.push_back(offset);
	}

	// Air the parent no longer touches with its own solids: the density band the removed pieces carried.
	for (size_t k = 0; k < n; k++) {
		if (s[k].d == 0 || s[k].d >= 128) continue;
		const int x = (int)(k % nx), y = (int)((k / nx) % ny), z = (int)(k / (nx * ny));
		bool near = false;
		for (int a = 0; a < 26 && !near; a++) {
			const int qx = x + N26[a][0], qy = y + N26[a][1], qz = z + N26[a][2];
			if (qx < 0 || qx >= nx || qy < 0 || qy >= ny || qz < 0 || qz >= nz) continue;
			near = keep_mask[idx(qx, qy, qz, nx, ny)] != 0;
		}
		if (!near) cut[k] = 1;
	}
	bool any = false;
	for (uint8_t c : cut) any |= c != 0;
	if (!any) return sp;

	SdfGrid eg; // sd = -1 cell zeroes a sample; +127 leaves it alone
	eg.cell = cell;
	eg.origin[0] = eg.origin[1] = eg.origin[2] = 0;
	eg.n[0] = nx; eg.n[1] = ny; eg.n[2] = nz;
	eg.sd.resize(n);
	for (size_t k = 0; k < n; k++) eg.sd[k] = cut[k] ? -16 : 127;
	const Vec3 c(nx * cell * 0.5f, ny * cell * 0.5f, nz * cell * 0.5f), h = c + Vec3(2 * cell, 2 * cell, 2 * cell);
	const bool inner = vol.expose_inner;
	vol.expose_inner = false; // zeroing leaves the material alone
	vol.edit(MESH, ERASE, c, h, ID, 0, 255, 1, false, &eg);
	vol.expose_inner = inner;
	rebuild_bounds();
	return sp;
}

bool probe_contact(const Volume &a, const Pose &pa, int x, int y, int z, const Volume &b, const Pose &pb, int out[3]) {
	const float cell = a.cell, d0 = a.get(x, y, z).d;
	for (int ax = 0; ax < 3; ax++)
		for (int side = 0; side < 2; side++) {
			const int d[3] = {ax == 0 ? (side ? -1 : 1) : 0, ax == 1 ? (side ? -1 : 1) : 0, ax == 2 ? (side ? -1 : 1) : 0};
			const float d1 = a.get(x + d[0], y + d[1], z + d[2]).d;
			if (d1 >= 128) continue; // not a surface along this axis
			float t = d0 > d1 ? (d0 - 127.5f) / (d0 - d1) : 0.0f; // cells to the 127.5 crossing
			t += 0.25f; // step past the surface: a one-cell wall's gradient is zero, so probe per axis
			const Vec3 p = pa.to(Vec3((x + d[0] * t) * cell, (y + d[1] * t) * cell, (z + d[2] * t) * cell));
			const Vec3 q = pb.from(p);
			if (b.density(q) < 127.5f) continue;
			const int bx = (int)std::floor(q.x / b.cell), by = (int)std::floor(q.y / b.cell), bz = (int)std::floor(q.z / b.cell);
			int best = 0;
			float bd = -1;
			for (int c = 0; c < 8; c++) {
				const float v = b.get(bx + (c & 1), by + ((c >> 1) & 1), bz + ((c >> 2) & 1)).d;
				if (v > bd) { bd = v; best = c; }
			}
			out[0] = bx + (best & 1);
			out[1] = by + ((best >> 1) & 1);
			out[2] = bz + ((best >> 2) & 1);
			return true;
		}
	return false;
}

} // namespace dkv