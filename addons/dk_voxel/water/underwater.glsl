#[compute]
#version 450

// VoxelUnderwaterEffect: the image tinted, its uv wobbled, read from a snapshot of the colour buffer and written back.
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform sampler2D src; // the snapshot, linear filtering: the wobble is sub-pixel
layout(rgba16f, set = 0, binding = 1) uniform restrict writeonly image2D dst;

layout(push_constant, std430) uniform Params {
	ivec2 size;
	float time; // seconds
	float wobble;
	vec4 tint;
} pc;

void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, pc.size))) {
		return;
	}
	vec2 uv = (vec2(p) + 0.5) / vec2(pc.size);
	uv += 0.00035 * pc.wobble * sin((uv.x + uv.y) * 25.0 + 3.0 * pc.time);
	imageStore(dst, p, textureLod(src, uv, 0.0) * vec4(pc.tint.rgb, 1.0));
}
