#[compute]
#version 450

// VoxelUnderwaterEffect: the image read from a snapshot of the colour buffer with its uv wobbled, caustics on what
// lies below the water level, tinted, written back. After the transparent pass, so after any look pass (the demo's
// cel bands would swallow the caustics' brightness).
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D src; // the snapshot, linear filtering: the wobble is sub-pixel
layout(rgba16f, set = 0, binding = 1) uniform restrict writeonly image2D dst;
layout(set = 0, binding = 2) uniform sampler2D depth_buf; // texelFetch only
layout(set = 0, binding = 3) uniform sampler2D water_normal_tex; // the water's wave normal map, mipmapped, repeat

layout(push_constant, std430) uniform Params {
	mat4 inv_view_proj; // clip (y down the image, reverse Z) to world
	ivec2 size;
	float time; // seconds
	float wobble;
	vec4 tint;
	float level; // the camera's water level, world y
	float wave_speed;
	float fog_density; // k of the water fog 1 - e^(-(k d)^2)
	float caustics; // 0 = off (no normal texture)
	vec4 cam_pos; // world, w unused
} pc;

// Keep in sync with water_waves.gdshaderinc (WATER_WIND, water_caustic). `lod` replaces textureQueryLod, which
// compute shaders lack.
const vec2 WATER_WIND = vec2(0.0100, 0.0060);

float water_caustic(vec2 xz, float time, float lod) {
	const float D = 4.0 / 256.0; // four texels: one is below the 8-bit steps of the normal map
	vec2 w = WATER_WIND * (pc.wave_speed * time);
	vec2 a = xz * 0.08 + w;
	vec2 b = xz * 0.06 - w;
	vec2 n0 = textureLod(water_normal_tex, a, lod).rg + textureLod(water_normal_tex, b, lod).rg;
	vec2 nx = textureLod(water_normal_tex, a + vec2(D, 0.0), lod).rg + textureLod(water_normal_tex, b + vec2(D, 0.0), lod).rg;
	vec2 ny = textureLod(water_normal_tex, a + vec2(0.0, D), lod).rg + textureLod(water_normal_tex, b + vec2(0.0, D), lod).rg;
	float c = -((nx.x - n0.x) + (ny.y - n0.y)) * 3.0;
	return pow(1.0 - min(abs(c) / 0.35, 1.0), 3.0) * 0.65 + 0.35;
}

// The shorter of two footprint vectors, skipping a zero one (clamped at the image edge).
vec3 nearer(vec3 a, vec3 b) {
	return dot(a, a) > 0.0 && (dot(b, b) == 0.0 || dot(a, a) < dot(b, b)) ? a : b;
}

vec3 world_at(ivec2 p) {
	vec2 ndc = (vec2(p) + 0.5) / vec2(pc.size) * 2.0 - 1.0;
	vec4 w = pc.inv_view_proj * vec4(ndc, texelFetch(depth_buf, p, 0).r, 1.0);
	return w.xyz / w.w;
}

void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, pc.size))) {
		return;
	}
	vec2 uv = (vec2(p) + 0.5) / vec2(pc.size);
	// Two octaves: one slow swell over the frame plus a faster one that reads as ripple.
	uv += 0.0008 * pc.wobble * (sin((uv.x + uv.y) * 25.0 + 3.0 * pc.time)
			+ 0.6 * sin((uv.x * 2.3 - uv.y * 1.7) * 11.0 + 2.2 * pc.time));
	vec4 col = textureLod(src, uv, 0.0);

	// Caustics on what lies below the water level (not the sky), from this pixel's own depth. Faded by the fog in
	// front of it, as if applied before the fog.
	if (pc.caustics > 0.0 && texelFetch(depth_buf, p, 0).r > 0.0) {
		vec3 wp = world_at(p);
		// 5 cm under the level: the water surface itself writes depth at the level, and must not flicker in and out.
		if (wp.y < pc.level - 0.05) {
			// The pixel's footprint on the ground, from the nearer neighbour on each axis (no junk at silhouettes).
			ivec2 m = pc.size - 1;
			vec3 dx = nearer(world_at(min(p + ivec2(1, 0), m)) - wp, wp - world_at(max(p - ivec2(1, 0), ivec2(0))));
			vec3 dy = nearer(world_at(min(p + ivec2(0, 1), m)) - wp, wp - world_at(max(p - ivec2(0, 1), ivec2(0))));
			float lod = log2(max(max(length(dx.xz), length(dy.xz)) * 0.08 * float(textureSize(water_normal_tex, 0).x), 1e-6));
			// The pattern is projected on world xz: it fades out on steep faces instead of streaking down them.
			vec3 nrm = cross(dx, dy);
			float up = dot(nrm, nrm) > 0.0 ? abs(normalize(nrm).y) : 1.0;
			float kd = pc.fog_density * length(wp - pc.cam_pos.xyz);
			col.rgb *= 1.0 + (water_caustic(wp.xz, pc.time, lod) - 0.5) * 1.6 * exp(-kd * kd) * smoothstep(0.3, 0.7, up);
		}
	}
	imageStore(dst, p, col * vec4(pc.tint.rgb, 1.0));
}
