// Water waves and caustics, shared by voxel_water.gdshader and (for caustics) the terrain shader. World space
// throughout, so the pattern is continuous across quads, chunks and LODs.
//
// Unbound-style waves from one tileable noise texture at four scales spanning 80x, each drifting at its own
// speed; the 1/20x layer is what keeps the eye from finding the tile. Techniques and tuning numbers after
// Complementary Reimagined's Unbound water; nothing of its code or textures.

uniform float wave_speed = 1.0;
uniform float wave_strength = 1.0;
// Repeats per metre of the medium (1x) layer: it repeats every 20 m, the small one every 5 m, the big ones
// every 80 m and 400 m.
uniform float wave_scale = 0.05;
uniform sampler2D water_normal_tex : filter_linear_mipmap_anisotropic, repeat_enable; // NoiseTexture2D normal map
// The same noise as height; only the parallax reads it, where anisotropic filtering buys nothing visible.
uniform sampler2D water_height_tex : filter_linear_mipmap, repeat_enable;

// Base drift in medium-layer repeats per second at wave_speed 1 (0.23 m/s); each layer drifts a multiple of it.
const vec2 WATER_WIND = vec2(0.0100, 0.0060);
// Tangent slope per unit of summed layer normal, before wave_strength.
const float WATER_BUMP = 0.12;

vec2 water_slope(vec2 uv, float scale, float drift, float time) {
	return texture(water_normal_tex, uv * scale + WATER_WIND * (drift * wave_speed * time)).rg * 2.0 - 1.0;
}

// Medium + big layer height about 0, for the parallax.
float water_parallax_height(vec2 uv, float time) {
	vec2 w = WATER_WIND * (wave_speed * time);
	return texture(water_height_tex, uv + w).r + texture(water_height_tex, uv * 0.25 + w * 0.5).r - 1.0;
}

// Tangent-space wave normal (z = the surface normal) at plane coordinates `xz` (metres). view_ts: unit vector
// from the surface toward the camera, tangent space. fresnel: 1 - dot(geometric normal, view). n_light: the
// "light normal" for the sun highlight, the small and medium layers only.
vec3 water_wave_normal(vec2 xz, vec3 view_ts, float time, float fresnel, out vec3 n_light) {
	vec2 uv = xz * wave_scale;
	// Parallax: step the uv along the view by the medium and big layers' height, so waves read as having depth.
	// Two iterations, not the spec's four, for the frame budget (Task 8 round 1): the fixed-point step has mostly
	// converged by then.
	vec2 slope = view_ts.xy / max(view_ts.z, 0.2);
	vec2 off = vec2(0.0);
	for (int i = 0; i < 2; i++) {
		off = -0.01 * slope * water_parallax_height(uv + off, time);
	}
	uv += off;
	vec2 nl = 0.75 * water_slope(uv, 4.0, 2.0, time) // small
			+ 1.7 * water_slope(uv, 1.0, 1.0, time); // medium
	vec2 n = nl + 2.0 * water_slope(uv, 0.25, 0.5, time) // big
			+ 2.0 * water_slope(uv, 0.05, 0.05, time); // big, the one that hides the tile
	float bump = WATER_BUMP * wave_strength * (1.0 - 0.7 * fresnel); // flatter toward grazing angles
	n *= bump;
	n_light = normalize(vec3(nl * bump, 1.0));
	vec3 nt = normalize(vec3(n, 1.0));
	// A normal tilted so far that the reflected view ray would point into the water is pulled back toward the
	// geometric normal.
	for (int i = 0; i < 4 && reflect(-view_ts, nt).z < 0.02; i++) {
		nt = normalize(vec3(nt.xy * 0.5, nt.z));
	}
	return nt;
}

// Caustic brightness at world `xz` on a lit bed, 0.35..1.0: two layers of the wave texture at scales 0.08 and
// 0.06 drifting in opposite directions; the finite-difference divergence of their summed normals is taken, and
// its zero crossings, which close into cells, are the bright net (a mapping of the divergence itself gave soft
// blobs, not a net).
float water_caustic(vec2 xz, float time) {
	const float D = 4.0 / 256.0; // four texels: one is below the 8-bit steps of the normal map
	vec2 w = WATER_WIND * (wave_speed * time);
	vec2 a = xz * 0.08 + w;
	vec2 b = xz * 0.06 - w;
	float l = textureQueryLod(water_normal_tex, a).x; // one mip for all six taps, without the anisotropic cost
	vec2 n0 = textureLod(water_normal_tex, a, l).rg + textureLod(water_normal_tex, b, l).rg;
	vec2 nx = textureLod(water_normal_tex, a + vec2(D, 0.0), l).rg + textureLod(water_normal_tex, b + vec2(D, 0.0), l).rg;
	vec2 ny = textureLod(water_normal_tex, a + vec2(0.0, D), l).rg + textureLod(water_normal_tex, b + vec2(0.0, D), l).rg;
	float c = -((nx.x - n0.x) + (ny.y - n0.y)) * 3.0;
	return pow(1.0 - min(abs(c) / 0.35, 1.0), 3.0) * 0.65 + 0.35;
}
