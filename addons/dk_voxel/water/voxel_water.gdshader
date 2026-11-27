// The voxel water surface (VoxelWorld.water_material): Unbound-style depth clarity, multi-scale parallax waves and
// refraction, after Complementary Reimagined's "Unbound" water (techniques and tuning numbers only).
//
// Reads `scene_color_tex`, the opaque image copied before the transparent pass (VoxelSceneColorEffect), and the
// depth buffer. It composes the refracted scene itself, so ALPHA is 1: the water colour goes in ALBEDO (lit by
// the scene) weighted by the opacity, the scene behind in EMISSION weighted by the rest. Without a live copy
// (scene_color_ready false: the editor, before the first copy, the effect switched off) it is plain alpha
// blending of the water colour, unrefracted.
//
// The water mesh carries position and normal only; everything here is world space. Top faces take the waves in
// x/z, side faces in the plane of their dominant axis.
shader_type spatial;
render_mode blend_mix, cull_disabled, depth_draw_opaque;

#include "res://addons/dk_voxel/water/water_waves.gdshaderinc"

uniform vec3 water_color : source_color = vec3(0.13, 0.20, 0.27);
uniform float refraction_intensity = 2.0;
// Top faces fade in over this much water depth below the surface (metres), so shores have no line.
uniform float shore_fade_depth = 0.75;
uniform sampler2D scene_color_tex : filter_linear, repeat_disable;
uniform bool scene_color_ready = false; // set by VoxelSceneColorEffect while scene_color_tex is live
uniform sampler2D depth_tex : hint_depth_texture, filter_nearest, repeat_disable;

varying vec3 wpos;
varying vec3 wnrm;

void vertex() {
	wpos = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
	wnrm = mat3(MODEL_MATRIX) * NORMAL;
}

// View-space position of the opaque scene at `uv` (the sky is very far).
vec3 scene_view_pos(vec2 uv, mat4 inv_proj) {
	float d = max(texture(depth_tex, uv).r, 1e-7); // reverse Z: 0 is the far plane
	vec4 p = inv_proj * vec4(uv * 2.0 - 1.0, d, 1.0);
	return p.xyz / p.w;
}

void fragment() {
	vec3 ng = normalize(wnrm) * (FRONT_FACING ? 1.0 : -1.0);
	vec3 v = normalize(CAMERA_POSITION_WORLD - wpos);

	// Plane of the dominant axis; the tangent frame is that plane's axes made orthogonal to the normal.
	vec3 a = abs(ng);
	vec3 tu = a.y >= max(a.x, a.z) ? vec3(1.0, 0.0, 0.0) : (a.x >= a.z ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0));
	vec3 tv = a.y >= max(a.x, a.z) ? vec3(0.0, 0.0, 1.0) : vec3(0.0, 1.0, 0.0);
	vec3 T = normalize(tu - ng * dot(ng, tu));
	vec3 B = normalize(tv - ng * dot(ng, tv) - T * dot(T, tv));
	vec2 plane = vec2(dot(wpos, tu), dot(wpos, tv));
	float fresnel_geo = clamp(1.0 - dot(ng, v), 0.0, 1.0);
	vec3 nt = water_wave_normal(plane, vec3(dot(v, T), dot(v, B), dot(v, ng)), TIME, fresnel_geo);
	vec3 n = normalize(T * nt.x + B * nt.y + ng * nt.z);
	float fresnel = clamp(1.0 - dot(n, v), 0.0, 1.0);

	// Water thickness behind the pixel along the view ray, metres.
	float frag_dist = length(VERTEX);
	vec3 scene0 = scene_view_pos(SCREEN_UV, INV_PROJECTION_MATRIX);
	float t = length(scene0) - frag_dist;

	// Refraction: a drifting slope offsets the screen uv, less with distance and in thin water. Rejected where the
	// sample there is in front of the water (a foreground object) or, seen through a top face, above the water
	// level (the shore behind it).
	vec2 drift = texture(water_normal_tex, plane * (wave_scale * 0.5) - WATER_WIND * (0.7 * wave_speed * TIME)).rg * 2.0 - 1.0;
	vec2 uv = SCREEN_UV + drift * refraction_intensity * PROJECTION_MATRIX[1][1] / (3.0 + frag_dist) * 0.02 * clamp(t, 0.0, 1.0);
	vec3 rv = scene_view_pos(uv, INV_PROJECTION_MATRIX);
	float rt = length(rv) - frag_dist;
	bool above = ng.y > 0.5 && (INV_VIEW_MATRIX * vec4(rv, 1.0)).y > wpos.y + 0.02;
	if (rt > 0.0 && !above) {
		t = rt;
	} else {
		uv = SCREEN_UV;
	}

	// Clear in the shallows, toward water_color with depth, opaque at grazing angles.
	float alpha = 0.25 + 0.75 * (1.0 - exp(-0.075 * max(t, 0.0)));
	alpha = mix(alpha, 1.0, pow(fresnel, 4.0));
	// Clarity at the waterline: everything the water adds fades in with the water under it, so the surface meets the
	// shore with no line (the fresnel term alone puts ~0.57 there at grazing views). Top faces fade on the bed's depth
	// below the surface (unrefracted), over at least shore_fade_depth and at least ~6 pixels: at a far bank one pixel
	// spans metres of view ray, so a fade on the ray thickness would fit in one pixel. Side faces fade on the ray.
	float depth_v = wpos.y - (INV_VIEW_MATRIX * vec4(scene0, 1.0)).y;
	float shore_fade = ng.y > 0.5
			? smoothstep(0.0, max(shore_fade_depth, 6.0 * fwidth(depth_v)), depth_v)
			: smoothstep(0.0, 0.15, t);
	alpha *= shore_fade;

	if (scene_color_ready) {
		ALBEDO = water_color * alpha;
		EMISSION = texture(scene_color_tex, uv).rgb * (1.0 - alpha);
		ALPHA = 1.0;
	} else {
		ALBEDO = water_color;
		ALPHA = alpha;
	}
	NORMAL = normalize((VIEW_MATRIX * vec4(n, 0.0)).xyz);
	METALLIC = 0.0;
	ROUGHNESS = 0.1;
}
