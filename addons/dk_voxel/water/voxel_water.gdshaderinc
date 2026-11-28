// The voxel water surface (VoxelWorld.water_material): Unbound-style depth clarity, multi-scale parallax waves,
// refraction, screen-space reflections with a sky fallback, a sun highlight and caustics on the bed, after
// Complementary Reimagined's "Unbound" water (techniques and tuning numbers only).
//
// Reads `scene_color_tex`, the opaque image copied before the transparent pass (VoxelSceneColorEffect), and the
// depth buffer. It composes the refracted scene and the reflection itself, so ALPHA is 1: the water body is
// mixed with the reflection by Schlick fresnel F; the water colour goes in ALBEDO (lit by the scene) weighted by
// opacity * (1 - F), the scene behind in EMISSION weighted by the rest, plus the reflection * F. Godot's own
// specular is zeroed (SPECULAR 0, a custom light()) so a sky reflection from the environment cannot double it;
// the sun highlight comes from light(). Without a live copy (scene_color_ready false: the editor, before the
// first copy, the effect switched off) it is plain alpha blending of the water colour and the sky reflection,
// unrefracted, no SSR.
//
// The water mesh carries position and normal only; everything here is world space. Top faces take the waves in
// x/z, side faces in the plane of their dominant axis.
//
// From below (a back face while the camera is underwater, `water_camera_in`; with the camera in air a back face is
// the far side of a raised block or wall, shaded as before) the normal is flipped toward the camera and the
// surface shows the refracted view above: no water body (VoxelUnderwater's fog tints the water), reflection at half weight,
// and the transmitted view falling off toward grazing angles like total internal reflection.
//
// Included by voxel_water.gdshader (the water material's shader) and voxel_water_under.gdshader (WATER_UNSHADED: the
// same surface with no lighting, which VoxelUnderwater swaps in while the camera is in water).

#include "res://addons/dk_voxel/water/water_waves.gdshaderinc"

uniform vec3 water_color : source_color = vec3(0.06, 0.28, 0.36);
// Absorption of what is seen through the water, per channel and per metre (red dies first): the bed takes the water's
// colour with depth instead of showing through it as if the water were a faint grey tint.
uniform vec3 absorption = vec3(0.30, 0.10, 0.07);
uniform float refraction_intensity = 2.0;
// Top faces fade in over this much water depth below the surface (metres), so shores have no line.
uniform float shore_fade_depth = 0.75;
// Through a side face (placed water walls, raised blocks) the scene behind is not the water's thickness: it may be
// metres or the sky beyond the water's far side. The thickness there is capped at this (metres), so the opacity
// does not jump where the background changes from ground to sky.
uniform float side_thickness = 3.0;
uniform sampler2D scene_color_tex : filter_linear, repeat_disable;
uniform bool scene_color_ready = false; // set by VoxelSceneColorEffect while scene_color_tex is live
uniform bool water_camera_in = false; // pushed by VoxelWorld: the active camera is in water
uniform sampler2D depth_tex : hint_depth_texture, filter_nearest, repeat_disable;
// Screen-space reflection: ssr_steps steps along the reflected ray up to ssr_max_distance (metres), each
// SSR_GROWTH times the last, then 4 binary refinements.
uniform int ssr_steps = 10;
const float SSR_GROWTH = 1.3;
uniform float ssr_max_distance = 60.0;
// Sky fallback where the reflected ray leaves the screen or hits nothing: a gradient from sky_horizon_color to
// sky_color (zenith) shaped like Godot's ProceduralSkyMaterial (sky_curve); defaults are the demo sky's.
uniform vec3 sky_color : source_color = vec3(0.16, 0.36, 0.78);
uniform vec3 sky_horizon_color : source_color = vec3(0.72, 0.82, 0.92);
uniform float sky_curve = 0.15;
uniform float caustic_strength = 1.0;

varying vec3 wpos;
varying vec3 wnrm;
// fragment() -> light(): the sun highlight's light normal and geometric normal (view space), its weight (shore
// fade, SSR occlusion) and how far the wave texture has mipped down (0 near, 1 far).
varying vec3 hl_normal;
varying vec3 hl_geo;
varying float hl_weight;
varying float hl_far;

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

vec3 sky_reflection(vec3 dir) {
	float c = max(1.0 - acos(clamp(dir.y, -1.0, 1.0)) / (PI * 0.5), 0.0);
	return mix(sky_horizon_color, sky_color, clamp(1.0 - pow(1.0 - c, 1.0 / sky_curve), 0.0, 1.0));
}

// Reflected scene colour (rgb) and its weight (a; 0 = a miss, take the sky) for the view-space ray p + s * r.
// A hit is the first step behind the depth buffer by less than the step's own depth (thicker would be an
// occluder in front, which the ray passes behind), refined by bisection. Faded at the screen edge. A ray that
// ends with no hit but went behind the scene somewhere takes the colour at the first such sample: it passed
// behind something, so the sky would be wrong there (sky slivers along waterlines).
vec4 ssr(vec3 p, vec3 r, mat4 proj, mat4 inv_proj) {
	float len = ssr_max_distance;
	if (r.z > 0.0) {
		len = clamp((-p.z - 0.1) / r.z, 0.01, len); // toward the camera: stop short of the near plane
	}
	// Steps grow by SSR_GROWTH each, so the near reflection is resolved finely and the far end is still reached.
	vec3 stp = r * (len * (SSR_GROWTH - 1.0) / (pow(SSR_GROWTH, float(ssr_steps)) - 1.0));
	vec3 a = p;
	vec4 behind = vec4(0.0);
	for (int i = 0; i < ssr_steps; i++) {
		vec3 b = a + stp;
		vec4 c = proj * vec4(b, 1.0);
		vec2 uv = c.xy / c.w * 0.5 + 0.5;
		if (b.z > -0.01 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
			break;
		}
		float dz = scene_view_pos(uv, inv_proj).z - b.z; // > 0: the ray is behind the scene
		if (dz > 0.0 && behind.a == 0.0) {
			vec2 e = min(uv, 1.0 - uv);
			behind = vec4(uv, 1.0, smoothstep(0.0, 0.06, min(e.x, e.y)) + 1e-4);
		}
		if (dz > 0.0 && dz < max(abs(stp.z) * 1.5, 0.3)) {
			for (int k = 0; k < 4; k++) {
				vec3 m = (a + b) * 0.5;
				c = proj * vec4(m, 1.0);
				uv = c.xy / c.w * 0.5 + 0.5;
				if (scene_view_pos(uv, inv_proj).z > m.z) {
					b = m;
				} else {
					a = m;
				}
			}
			c = proj * vec4(b, 1.0);
			uv = c.xy / c.w * 0.5 + 0.5;
			vec2 e = min(uv, 1.0 - uv);
			float edge = smoothstep(0.0, 0.06, min(e.x, e.y));
			return vec4(texture(scene_color_tex, uv).rgb, edge);
		}
		a = b;
		stp *= SSR_GROWTH;
	}
	return behind.a > 0.0 ? vec4(texture(scene_color_tex, behind.xy).rgb, behind.a) : vec4(0.0);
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
	vec3 nlt;
	vec3 nt = water_wave_normal(plane, vec3(dot(v, T), dot(v, B), dot(v, ng)), TIME, fresnel_geo, nlt);
	vec3 n = normalize(T * nt.x + B * nt.y + ng * nt.z);
	vec3 nl = normalize(T * nlt.x + B * nlt.y + ng * nlt.z);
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
	vec3 bed = rv;
	if (rt > 0.0 && !above) {
		t = rt;
	} else {
		uv = SCREEN_UV;
		bed = scene0;
	}
	if (ng.y <= 0.5) {
		t = min(t, side_thickness);
	}

	// Clear in the shallows, toward water_color with depth, opaque at grazing angles.
	float f4 = pow(fresnel, 4.0);
#ifdef WATER_UNSHADED
	bool below = !FRONT_FACING; // only drawn while the camera is in water
#else
	bool below = !FRONT_FACING && water_camera_in; // the surface seen from under the water
#endif
	float alpha = below ? 0.0 : mix(0.25 + 0.75 * (1.0 - exp(-0.075 * max(t, 0.0))), 1.0, f4);
	// Clarity at the waterline: everything the water adds fades in with the water under it, so the surface meets the
	// shore with no line (the fresnel term alone puts ~0.57 there at grazing views). Top faces fade on the bed's depth
	// below the surface (unrefracted), over at least shore_fade_depth and at least ~6 pixels: at a far bank one pixel
	// spans metres of view ray, so a fade on the ray thickness would fit in one pixel. Side faces fade on the ray.
	float depth_v = wpos.y - (INV_VIEW_MATRIX * vec4(scene0, 1.0)).y;
	float shore_fade = below ? 1.0 // from below the view is the air above, there is no shore to fade
			: ng.y > 0.5 ? smoothstep(0.0, max(shore_fade_depth, 6.0 * fwidth(depth_v)), depth_v)
			: smoothstep(0.0, 0.15, t);
	alpha *= shore_fade;

	// Reflection: SSR of the scene, the sky where it misses. Mixed by Schlick fresnel (F0 0.02), faded at the
	// shore like everything else the water adds.
	vec3 nv = normalize((VIEW_MATRIX * vec4(n, 0.0)).xyz);
	// The march is skipped where the reflection hardly shows (F below 0.025, views steeper than ~40 degrees over the
	// water) and fades in up to F 0.05, so there is no step: it costs most where it matters least.
	float F = (0.02 + 0.98 * pow(fresnel, 5.0)) * shore_fade * (below ? 0.5 : 1.0);
	// From below a reflected ray goes down into the water: where SSR misses, the water colour, not the sky.
	vec3 refl = below ? water_color : sky_reflection(reflect(-v, n));
	vec4 hit = vec4(0.0);
	if (scene_color_ready && F > 0.025) {
		vec3 p0 = VERTEX + nv * (frag_dist * 0.025 * (1.0 - fresnel) + 0.05);
		hit = ssr(p0, reflect(normalize(VERTEX), nv), PROJECTION_MATRIX, INV_PROJECTION_MATRIX);
		hit.a *= smoothstep(0.025, 0.05, F);
		refl = mix(refl, hit.rgb, hit.a);
	}

	// Sun highlight (in light()): the light normal, and how far the small layer has mipped down, so distant
	// sparkle settles to a flat value instead of strobing. Hidden where the reflection shows the scene.
	hl_normal = normalize((VIEW_MATRIX * vec4(nl, 0.0)).xyz);
	hl_geo = normalize((VIEW_MATRIX * vec4(ng, 0.0)).xyz);
	hl_far = smoothstep(0.5, 3.0, textureQueryLod(water_normal_tex, plane * (wave_scale * 4.0)).x);
	hl_weight = shore_fade * (1.0 - hit.a);

	// The share of the scene behind that comes through; from below it falls off toward grazing angles.
	float trans = (1.0 - alpha) * (1.0 - F) * (below ? 1.0 - 0.9 * max(0.5 * sqrt(f4), f4) : 1.0);

	if (scene_color_ready) {
		// Caustics on the bed seen through a top face, fading with the water's thickness. Not through side faces:
		// what shows there is behind the water, not under it.
		float caustic = 1.0;
		float caustic_w = caustic_strength * exp(-0.3 * max(t, 0.0)) * shore_fade;
		if (ng.y > 0.5 && caustic_w > 0.01) { // not on deep water, where it would not show
			vec3 bed_w = (INV_VIEW_MATRIX * vec4(bed, 1.0)).xyz;
			caustic += caustic_w * (water_caustic(bed_w.xz, TIME) - 0.5);
		}
		vec3 scene = texture(scene_color_tex, uv).rgb * exp(-absorption * max(t, 0.0));
		// From below: past the critical angle (refract gives 0) the surface mirrors the fogged water below, the
		// water colour, whatever is above it. Inside, the copy's sky is under the water fog (VoxelUnderwater fogs
		// the sky), so the sky gradient along the refracted ray is drawn instead: Snell's window.
		if (below) {
			vec3 rd = refract(-v, n, 1.33);
			if (dot(rd, rd) == 0.0) {
				scene = water_color;
			} else if (texture(depth_tex, uv).r == 0.0) {
				scene = sky_reflection(rd);
			}
		}
#ifdef WATER_UNSHADED
		ALBEDO = water_color * alpha * (1.0 - F) + scene * caustic * trans + refl * F; // unlit: alpha is 0 from below
#else
		ALBEDO = water_color * alpha * (1.0 - F);
		EMISSION = scene * caustic * trans + refl * F;
#endif
		ALPHA = 1.0;
	} else {
		// Plain blending: out = dst * trans + water * alpha * (1 - F) + refl * F.
		float a_out = max(1.0 - trans, 1e-4);
#ifdef WATER_UNSHADED
		ALBEDO = (water_color * alpha * (1.0 - F) + refl * F) / a_out;
#else
		ALBEDO = water_color * alpha * (1.0 - F) / a_out;
		EMISSION = refl * F / a_out;
#endif
		ALPHA = a_out;
	}
	NORMAL = nv;
	METALLIC = 0.0;
	ROUGHNESS = 0.0;
	SPECULAR = 0.0;
}

#ifndef WATER_UNSHADED
// Lambert diffuse for the water colour, plus the sun highlight: a sharp GGX lobe on the light normal, scaled by
// Unbound's light-normal factor pow(dot(n, l) / max(dot(n_geo, l), 0.17) * 1.1, 4) * 0.24, which blends to 0.24
// with distance; the lobe widens with distance too, so a pixel covering many waves shows their average glint.
void light() {
	DIFFUSE_LIGHT += max(dot(NORMAL, LIGHT), 0.0) * ATTENUATION * LIGHT_COLOR / PI;
	if (LIGHT_IS_DIRECTIONAL && hl_weight > 0.0) {
		vec3 h = normalize(LIGHT + VIEW);
		float nh = max(dot(hl_normal, h), 0.0);
		float nl = max(dot(hl_normal, LIGHT), 0.0);
		float mult = mix(pow(nl / max(dot(hl_geo, LIGHT), 0.17) * 1.1, 4.0) * 0.24, 0.24, hl_far);
		float a2 = pow(mix(0.015, 0.1, hl_far), 2.0);
		float q = nh * nh * (a2 - 1.0) + 1.0;
		float vh = max(dot(VIEW, h), 0.05);
		float f = 0.02 + 0.98 * pow(1.0 - vh, 5.0);
		// No early-out by lobe angle: any cutoff leaves a visible outline, the tail of so bright a peak still shows.
		SPECULAR_LIGHT += a2 / (PI * q * q) * f * 0.25 / (vh * vh) * nl * mult * hl_weight * ATTENUATION * LIGHT_COLOR / PI;
	}
}
#endif
