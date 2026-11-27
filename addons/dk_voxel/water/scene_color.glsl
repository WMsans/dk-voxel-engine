#[compute]
#version 450

// VoxelSceneColorEffect's copy of the colour buffer (which has no copy-from usage, so texture_copy cannot read it).
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(rgba16f, set = 0, binding = 0) uniform restrict readonly image2D src;
layout(rgba16f, set = 0, binding = 1) uniform restrict writeonly image2D dst;

void main() {
	ivec2 p = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(p, imageSize(dst)))) {
		return;
	}
	imageStore(dst, p, imageLoad(src, p));
}
