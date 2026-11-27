// Water surface mesher: surface nets over the "filled" field (solid or water), on mesh_chunk's samples. Flat
// water needs no QEF: a cell's vertex is the mean of its edge crossings, and only the faces whose filled side
// is water are drawn, so water-air faces show and terrain-air and water-terrain faces do not. The top sheet
// also runs a few samples over the terrain at the waterline, so it ends inside the shore and the depth test
// hides the overlap.
#include "voxel_volume.h"

#include <cstring>
#include <memory>

namespace dkv {

namespace {

constexpr int P = MESH_PAD, G = CHUNK + 2 * P, CN = CHUNK + 1; // samples -P..CHUNK+P-1, cells -1..15: the layout of voxel_mesher.cpp
inline int LI(int x, int y, int z) { return ((z + P) * G + (y + P)) * G + (x + P); }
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

struct WaterScratch {
	uint8_t F[G * G * G], S[G * G * G]; // F: 0 empty, 1 solid, 2 water. S: the top sheet covers this sample's +y edge
	int8_t dist[G * G];
	int32_t cellv[CN * CN * CN];
	std::vector<int> queue;
};

} // namespace

// ponytail: LOD1/2 chunks carry full-resolution water; merge coplanar quads if water triangle counts show up in
// get_stats().
void Volume::mesh_water(const uint8_t *D, const uint8_t *M, MeshData &out) const {
	static thread_local std::unique_ptr<WaterScratch> scratch;
	if (!scratch) scratch = std::make_unique<WaterScratch>();
	WaterScratch &W = *scratch;
	uint8_t *F = W.F, *S = W.S;
	int32_t *cellv = W.cellv;
	for (int i = 0; i < G * G * G; i++) F[i] = D[i] >= 128 ? 1 : is_water(Voxel{D[i], M[i]}) ? 2 : 0;
	memset(S, 0, sizeof W.S);
	std::fill(cellv, cellv + CN * CN * CN, -1);

	// The top sheet, row by row: every water sample with air above it, and from there (8-connected) the
	// "shelves", solid samples with air above whose ground is under the waterline, up to WATER_REACH samples
	// out. A barrier, a wall (solid above too) or a shelf whose ground reaches the waterline, takes the sheet
	// one step in and stops it. A sheet over a shelf covers a submerged rock top and runs up a gentle shore,
	// whose ground rises, until it is buried; the step into a barrier buries its edge at a steep shore. A
	// diagonal step between two barriers is not taken, so a thin wall at 45 degrees stops the sheet too. The
	// reach is read only from the copied samples, which go WATER_REACH + 2 out, so both chunks find the same
	// sheet on their shared cells.
	// ponytail: the sheet's edge is buried in the shore when (WATER_REACH - 1) * slope >= half a cell, so a shore
	// flatter than 0.5 / (WATER_REACH - 1) (about 0.17; it holds at 0.2) can leave it over dry ground, up to half
	// a cell above it at the flattest. Raise WATER_REACH (MESH_PAD follows) if such shores show a dry strip.
	for (int y = -P; y < CHUNK + P - 1; y++) {
		W.queue.clear();
		for (int z = -P; z < CHUNK + P; z++)
			for (int x = -P; x < CHUNK + P; x++) {
				const int n = (z + P) * G + (x + P), l = LI(x, y, z);
				W.dist[n] = -1;
				if (F[l] == 2 && F[l + G] == 0) { // LI(x, y + 1, z) = l + G
					W.dist[n] = 0;
					S[l] = 1;
					W.queue.push_back(n);
				}
			}
		// A wall, or a shelf whose ground is at or over the waterline (its iso crossing at t >= 0.5).
		auto barrier = [&](int l) { return F[l] == 1 && (F[l + G] == 1 || (F[l + G] == 0 && D[l] + D[l + G] >= 255)); };
		for (size_t q = 0; q < W.queue.size(); q++) {
			const int n = W.queue[q], x = n % G - P, z = n / G - P;
			for (int dz = -1; dz <= 1; dz++)
				for (int dx = -1; dx <= 1; dx++) {
					const int nx = x + dx, nz = z + dz;
					if (nx < -P || nx >= CHUNK + P || nz < -P || nz >= CHUNK + P) continue;
					const int l = LI(nx, y, nz), m = (nz + P) * G + (nx + P);
					if (F[l] != 1 || S[l] || F[l + G] == 2) continue;
					if (dx && dz && barrier(LI(nx, y, z)) && barrier(LI(x, y, nz))) continue; // through a diagonal wall
					if (barrier(l)) S[l] = 1; // buried, and the sheet goes no further
					else if (W.dist[n] < WATER_REACH) { // a shelf under the waterline
						W.dist[m] = W.dist[n] + 1;
						S[l] = 1;
						W.queue.push_back(m);
					}
				}
		}
	}

	// One vertex per cell the surface passes through, made on first use.
	auto vert = [&](int i, int j, int k) -> int32_t {
		int32_t &id = cellv[CI(i, j, k)];
		if (id >= 0) return id;
		Vec3 sum, nr; // nr: the water-to-air directions of the water-air crossings, and up for the sheet
		int n = 0, nl = 0; // nl: the cell's +y edges under the sheet or at a water bottom
		float lx = 0, lz = 0;
		bool shore = false;
		for (int e = 0; e < 4; e++) {
			const int l0 = LI(i + (e & 1), j, k + (e >> 1));
			if (!S[l0] && !(F[l0] == 0 && F[l0 + G] == 2)) continue;
			lx += e & 1; lz += e >> 1; nl++;
			if (F[l0] == 1) nr.y += 1; // over terrain: no water-air crossing below adds it
		}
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
				if (!solid) nr[a] += F[l0] == 2 ? 1.0f : -1.0f;
				Vec3 p((float)(c0[0] - i), (float)(c0[1] - j), (float)(c0[2] - k));
				p[a] += solid ? (127.5f - D[l0]) / ((float)D[l1] - D[l0]) : 0.5f;
				sum = sum + p;
				n++;
			}
		}
		Vec3 f;
		if (nl) { // a waterline cell: at the water height, over the middle of its sheet columns, so a flat top
			// stays flat (and on a grid, unfolded) to the rim and into the shore
			f = Vec3(lx / nl, 0.5f, lz / nl);
		} else {
			f = sum * (1.0f / n);
			// The foot of a water wall standing on terrain: the mean lies off the terrain, inside the water. Pull
			// it onto the terrain's iso (two Newton steps on the trilinear density, in the cell), so the wall
			// meets the ground.
			float dc[8];
			for (int c = 0; c < 8; c++) dc[c] = D[LI(i + (c & 1), j + ((c >> 1) & 1), k + (c >> 2))];
			for (int it = 0; shore && it < 2; it++) {
				Vec3 g;
				const float d = trilerp(dc, f, g);
				if (g.dot(g) < 1e-6f) break;
				f = f + g * ((127.5f - d) / g.dot(g));
				for (int a = 0; a < 3; a++) f[a] = std::clamp(f[a], 0.0f, 1.0f);
			}
		}
		// Normal: out of the water across its water-air crossings and the sheet only, so terrain at a shore does
		// not tilt it.
		nr = nr.norm();
		id = (int32_t)(out.wpos.size() / 3);
		// Snapped as the terrain's vertices are (voxel_mesher.cpp emit), so a border vertex is bit-exact from either chunk.
		out.wpos.insert(out.wpos.end(), {(i + std::round(f.x * 4096.0f) / 4096.0f) * cell, (j + std::round(f.y * 4096.0f) / 4096.0f) * cell, (k + std::round(f.z * 4096.0f) / 4096.0f) * cell});
		out.wnrm.insert(out.wnrm.end(), {nr.x, nr.y, nr.z});
		return id;
	};

	// One quad per sign-changing edge this chunk owns (as the terrain mesher) whose filled end is water, and one
	// per +y edge under the sheet.
	for (int k = 0; k < CHUNK; k++)
		for (int j = 0; j < CHUNK; j++)
			for (int i = 0; i < CHUNK; i++) {
				const uint8_t f0 = F[LI(i, j, k)];
				for (int a = 0; a < 3; a++) {
					int c1[3] = {i, j, k};
					c1[a]++;
					const uint8_t f1 = F[LI(c1[0], c1[1], c1[2])];
					const bool s0 = f0 != 0;
					if (!(a == 1 && S[LI(i, j, k)]) && (s0 == (f1 != 0) || (s0 ? f0 : f1) != 2)) continue;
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
