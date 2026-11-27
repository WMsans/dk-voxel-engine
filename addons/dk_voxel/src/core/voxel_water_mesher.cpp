// Water surface mesher: surface nets over the "filled" field (solid or water), on mesh_chunk's samples. Flat
// water needs no QEF: a cell's vertex is the mean of its edge crossings, and only the faces whose filled side
// is water are drawn, so water-air faces show and terrain-air and water-terrain faces do not.
#include "voxel_volume.h"

namespace dkv {

namespace {

constexpr int G = CHUNK + 4, CN = CHUNK + 1; // samples -2..17, cells -1..15: the layout of voxel_mesher.cpp
inline int LI(int x, int y, int z) { return ((z + 2) * G + (y + 2)) * G + (x + 2); }
inline int CI(int x, int y, int z) { return ((z + 1) * CN + (y + 1)) * CN + (x + 1); }

// Trilinear over a cell's 8 corners (corner c at offset (c & 1, c >> 1 & 1, c >> 2)), and its gradient.
float trilerp(const float v[8], Vec3 f, Vec3 &grad) {
	float r = 0;
	grad = Vec3();
	for (int c = 0; c < 8; c++) {
		const float wx = c & 1 ? f.x : 1 - f.x, wy = c & 2 ? f.y : 1 - f.y, wz = c & 4 ? f.z : 1 - f.z;
		const float sx = c & 1 ? 1.0f : -1.0f, sy = c & 2 ? 1.0f : -1.0f, sz = c & 4 ? 1.0f : -1.0f;
		r += wx * wy * wz * v[c];
		grad = grad + Vec3(sx * wy * wz, wx * sy * wz, wx * wy * sz) * v[c];
	}
	return r;
}

} // namespace

// ponytail: LOD1/2 chunks carry full-resolution water; merge coplanar quads if water triangle counts show up in
// get_stats().
void Volume::mesh_water(const uint8_t *D, const uint8_t *M, MeshData &out) const {
	uint8_t F[G * G * G]; // 0 empty, 1 solid, 2 water
	for (int i = 0; i < G * G * G; i++) F[i] = D[i] >= 128 ? 1 : is_water(Voxel{D[i], M[i]}) ? 2 : 0;
	int32_t cellv[CN * CN * CN];
	std::fill(cellv, cellv + CN * CN * CN, -1);

	// One vertex per cell the surface passes through, made on first use.
	auto vert = [&](int i, int j, int k) -> int32_t {
		int32_t &id = cellv[CI(i, j, k)];
		if (id >= 0) return id;
		Vec3 sum, nr; // nr: the water-to-air directions of the water-air crossings
		int n = 0;
		bool shore = false, level = false; // level: a water-air crossing along y, i.e. the cell holds a waterline
		for (int a = 0; a < 3; a++) {
			const int u = (a + 1) % 3, v = (a + 2) % 3;
			for (int e = 0; e < 4; e++) {
				int c0[3] = {i, j, k};
				c0[u] += e & 1; c0[v] += e >> 1;
				int c1[3] = {c0[0], c0[1], c0[2]};
				c1[a]++;
				const int l0 = LI(c0[0], c0[1], c0[2]), l1 = LI(c1[0], c1[1], c1[2]);
				if ((F[l0] != 0) == (F[l1] != 0)) continue;
				// A water-air crossing sits at the midpoint (flat water stays flat); a terrain-air one where the
				// terrain mesher puts it.
				const bool solid = F[l0] == 1 || F[l1] == 1;
				shore |= solid;
				if (!solid) {
					nr[a] += F[l0] == 2 ? 1.0f : -1.0f;
					level |= a == 1;
				}
				Vec3 p((float)(c0[0] - i), (float)(c0[1] - j), (float)(c0[2] - k));
				p[a] += solid ? (127.5f - D[l0]) / ((float)D[l1] - D[l0]) : 0.5f;
				sum = sum + p;
				n++;
			}
		}
		Vec3 f = sum * (1.0f / n);
		// A waterline cell keeps the water height (its water-air y crossings all sit at the midpoint), so a flat
		// top stays flat up to the rim and the shore.
		if (level) f.y = 0.5f;
		// At a shore the mean lies off the terrain, inside the water: pull it onto the terrain's iso (Newton steps
		// on the density, trilinear over the samples; across only, in x and z, in a waterline cell), so the
		// waterline meets the shore with no gap. Where the wall meets the waterline can be in the next cell, so
		// the vertex may move up to one cell out. Done in the cell's own frame, so a border cell gives the same
		// bits in both chunks.
		for (int it = 0; shore && it < 4; it++) {
			int b[3];
			Vec3 t, g;
			for (int a = 0; a < 3; a++) {
				b[a] = std::min((int)std::floor(f[a]), 1); // f stays in [-1, 2]
				t[a] = f[a] - b[a];
			}
			float dc[8];
			for (int c = 0; c < 8; c++) dc[c] = D[LI(i + b[0] + (c & 1), j + b[1] + ((c >> 1) & 1), k + b[2] + (c >> 2))];
			const float d = trilerp(dc, t, g);
			if (level) g.y = 0;
			if (g.dot(g) < 1e-6f) break;
			f = f + g * ((127.5f - d) / g.dot(g));
			for (int a = 0; a < 3; a++) f[a] = std::clamp(f[a], -1.0f, 2.0f);
		}
		// Normal: out of the water across its water-air crossings only, so terrain at a shore does not tilt it.
		nr = nr.norm();
		id = (int32_t)(out.wpos.size() / 3);
		// Snapped as the terrain's vertices are (voxel_mesher.cpp emit), so a border vertex is bit-exact from either chunk.
		out.wpos.insert(out.wpos.end(), {(i + std::round(f.x * 4096.0f) / 4096.0f) * cell, (j + std::round(f.y * 4096.0f) / 4096.0f) * cell, (k + std::round(f.z * 4096.0f) / 4096.0f) * cell});
		out.wnrm.insert(out.wnrm.end(), {nr.x, nr.y, nr.z});
		return id;
	};

	// One quad per sign-changing edge this chunk owns (as the terrain mesher) whose filled end is water.
	for (int k = 0; k < CHUNK; k++)
		for (int j = 0; j < CHUNK; j++)
			for (int i = 0; i < CHUNK; i++) {
				const uint8_t f0 = F[LI(i, j, k)];
				for (int a = 0; a < 3; a++) {
					int c1[3] = {i, j, k};
					c1[a]++;
					const uint8_t f1 = F[LI(c1[0], c1[1], c1[2])];
					const bool s0 = f0 != 0;
					if (s0 == (f1 != 0) || (s0 ? f0 : f1) != 2) continue;
					const int u = (a + 1) % 3, v = (a + 2) % 3;
					static const int DU[4] = {-1, 0, 0, -1}, DV[4] = {-1, -1, 0, 0}; // counter-clockwise seen from +axis
					int32_t id[4];
					Vec3 p[4];
					for (int q = 0; q < 4; q++) {
						int c[3] = {i, j, k};
						c[u] += DU[q]; c[v] += DV[q];
						id[q] = vert(c[0], c[1], c[2]);
						p[q] = Vec3(out.wpos[id[q] * 3], out.wpos[id[q] * 3 + 1], out.wpos[id[q] * 3 + 2]);
					}
					int tri[6] = {0, 1, 2, 0, 2, 3};
					if ((p[3] - p[1]).len() < (p[2] - p[0]).len()) { tri[0] = 1; tri[1] = 2; tri[2] = 3; tri[3] = 1; tri[4] = 3; tri[5] = 0; }
					for (int t = 0; t < 6; t += 3) { // Godot front faces are clockwise: flip when the surface faces +axis
						out.widx.push_back(id[tri[t]]);
						out.widx.push_back(id[tri[t + (s0 ? 2 : 1)]]);
						out.widx.push_back(id[tri[t + (s0 ? 1 : 2)]]);
					}
				}
			}
}

} // namespace dkv
