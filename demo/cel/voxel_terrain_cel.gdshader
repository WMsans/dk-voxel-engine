// voxel_terrain.gdshader for the cel look (CelEffect).
// Lambert and no specular, so the cel ramp sees view-independent light. Roughness and metallic come from the
// material set, except for the leaves, which take the top of the roughness range as their marker (the scallop
// pass reads it out of the normal-roughness buffer, see cel_outline.glsl).
shader_type spatial;
render_mode diffuse_lambert, specular_disabled;

// The material id whose voxels are leaves; CelEffect.light() sets it from its leaf_material.
uniform int leaf_material = -1;
// Bump radius in screen pixels, shared with cel_outline.glsl (CelEffect reads the project setting).
global uniform float leaf_bump_px;
// Last frame's lit image before the cel pass (rgb) and its view distance (a), and the view-projection it was drawn
// with; CelEffect pushes both each frame. A zero matrix = no reflections of the scene, only the sky.
global uniform sampler2D cel_lit : filter_linear, repeat_disable;
global uniform mat4 cel_lit_view_proj;

// leaf.gdshader lays its bumps around each clump's on-screen centre; a voxel canopy has no clumps, so
// bumps sit on a world-space lattice instead: 1 on a lattice point, falling as a semicircle to 0. The
// lattice of 2s is a subset of the lattice of s, so blending power-of-two levels never slides a bump.
float lattice_bumps(vec3 p, float s) {
	// Turned off the axes so the bumps don't line up along the voxel grid.
	const mat3 R = mat3(vec3(0.788, 0.547, -0.282), vec3(-0.488, 0.832, 0.264), vec3(0.379, -0.093, 0.921));
	vec3 q = R * p / s;
	float d = length(q - round(q)) / 0.7;
	return sqrt(max(1.0 - d * d, 0.0));
}

// Bump profile with bumps about 2 * leaf_bump_px apart on screen at this depth.
float leaf_profile(vec3 world, float view_z, mat4 proj, vec2 viewport) {
	float ppm = 0.5 * viewport.y * abs(proj[1][1]) / max(view_z, 0.1); // pixels per metre
	float level = log2(2.0 * leaf_bump_px / ppm);
	float s0 = exp2(floor(level));
	return mix(lattice_bumps(world, s0), lattice_bumps(world, 2.0 * s0), fract(level));
}

const int SSR_STEPS = 14;
const float SSR_GROWTH = 1.3; // each step is this much longer than the last: fine near, and still far
const float SSR_DISTANCE = 60.0; // metres
const float SSR_ROUGH_FADE = 0.3; // reflections fade out from this roughness to SSR_ROUGH_MAX, left to the sky
const float SSR_ROUGH_MAX = 0.5; // cel_outline.glsl draws no hue lines below it

float lit_distance(vec2 uv) {
	vec2 size = vec2(textureSize(cel_lit, 0));
	return texelFetch(cel_lit, ivec2(clamp(uv, vec2(0.0), vec2(0.9999)) * size), 0).a; // unfiltered: no depths between two surfaces
}

vec4 lit_color(vec2 uv) {
	vec2 e = min(uv, 1.0 - uv);
	return vec4(textureLod(cel_lit, uv, 0.0).rgb, smoothstep(0.0, 0.08, min(e.x, e.y))); // faded at the screen edge
}

// Last frame's scene along the world-space ray p + s * r: colour and weight (0 = nothing on screen there, keep the
// sky). Marched in last frame's clip space, where the ray is a straight line and w is the view distance, so a step
// is one add and one fetch, and the camera's motion needs no reprojection. The hit test is the water's
// (voxel_water.gdshaderinc): a step behind the scene by less than its own depth, refined by bisection; a ray that
// only ever passed behind something takes the colour where it first did.
vec4 scene_reflection(vec3 p, vec3 r) {
	vec4 a = cel_lit_view_proj * vec4(p, 1.0);
	if (a.w <= 0.0) {
		return vec4(0.0);
	}
	vec4 stp = cel_lit_view_proj * vec4(r, 0.0) * (SSR_DISTANCE * (SSR_GROWTH - 1.0) / (pow(SSR_GROWTH, float(SSR_STEPS)) - 1.0));
	vec4 behind = vec4(0.0);
	for (int i = 0; i < SSR_STEPS; i++) {
		vec4 b = a + stp;
		vec2 uv = b.xy / b.w * 0.5 + 0.5;
		if (b.w < 0.05 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
			break;
		}
		float dz = b.w - lit_distance(uv);
		if (dz > 0.0 && behind.a == 0.0) {
			behind = lit_color(uv);
		}
		if (dz > 0.0 && dz < max(abs(stp.w) * 1.5, 0.3)) {
			for (int k = 0; k < 4; k++) {
				vec4 m = (a + b) * 0.5;
				if (m.w > lit_distance(m.xy / m.w * 0.5 + 0.5)) {
					b = m;
				} else {
					a = m;
				}
			}
			return lit_color(b.xy / b.w * 0.5 + 0.5);
		}
		a = b;
		stp *= SSR_GROWTH;
	}
	return behind;
}

// Godot packs roughness into 7 bits of the normal-roughness buffer (roughness * 127/255), so the leaf marker
// only has ~10 steps to carry the bump profile: the scallop radii are quantized to 2 px at leaf_bump_px 20.
// Everything else is capped below the marker band; materials authored at 0.95..1.0 lose at most 0.05.
#define LEAF_ROUGHNESS 0.92
#define LEAF_ROUGHNESS_SPAN 0.08
#define VOXEL_FRAGMENT_HOOK \
	bool leaf = (t < 0.5 ? ia : ib) == leaf_material; \
	ROUGHNESS = leaf ? LEAF_ROUGHNESS + LEAF_ROUGHNESS_SPAN * leaf_profile(vpos, -VERTEX.z, PROJECTION_MATRIX, VIEWPORT_SIZE) : min(ROUGHNESS, 0.9); \
	RIM = 0.0; \
	/* Not marched where the reflection hardly shows: rough, or a dielectric seen head on. */ \
	float ssr_f = mix(0.04, 1.0, METALLIC) + pow(1.0 - clamp(dot(NORMAL, VIEW), 0.0, 1.0), 5.0); \
	float ssr_w = (1.0 - smoothstep(SSR_ROUGH_FADE, SSR_ROUGH_MAX, ROUGHNESS)) * smoothstep(0.045, 0.08, ssr_f); \
	if (ssr_w > 0.0) { \
		/* The mesh normal, not the normal map's: one ray direction per surface gives the bands a clean image. */ \
		vec3 ssr_n = object_space ? normalize(mat3(MODEL_MATRIX) * n) : n; \
		vec3 ssr_p = (INV_VIEW_MATRIX * vec4(VERTEX, 1.0)).xyz; \
		vec3 ssr_r = reflect(normalize(ssr_p - CAMERA_POSITION_WORLD), ssr_n); \
		RADIANCE = scene_reflection(ssr_p + ssr_n * (0.05 - VERTEX.z * 0.002), ssr_r); \
		RADIANCE.a *= ssr_w; \
	}

#include "res://addons/dk_voxel/voxel_terrain.gdshaderinc"
