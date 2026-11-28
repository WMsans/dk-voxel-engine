// voxel_water.gdshader with no lighting, for while the camera is in water (VoxelUnderwater swaps it in and back).
// From below the surface has no lit part: its water body is 0 (the fog tints the water) and the sun highlight faces
// away, so the lit pass, about 1.7 ms at 1080p on an M1 with the surface across half the screen, adds nothing there.
// Front faces are drawn unlit (the water body without sun or ambient). From under the water they show where no
// surface of this body is in between or the water sorts behind them: a dry pit dug inside the water, a nested or
// raised body seen from below, and the plain-alpha fallback (no scene copy), which blends rather than covers.
shader_type spatial;
render_mode blend_mix, cull_disabled, depth_draw_opaque, unshaded;

#define WATER_UNSHADED
#include "res://addons/dk_voxel/water/voxel_water.gdshaderinc"
