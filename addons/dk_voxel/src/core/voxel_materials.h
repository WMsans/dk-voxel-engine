// Godot-facing materials: one resource per material id, and the packing that turns their textures into the
// sampler arrays the terrain shader samples.
#pragma once
#include "voxel_world_state.h"

#include <godot_cpp/classes/resource.hpp>
#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/variant/color.hpp>
#include <godot_cpp/variant/string.hpp>
#include <godot_cpp/variant/typed_array.hpp>

using namespace godot;

namespace dkv {
// The shader declares the same number; tests/run_tests.gd fails if the two disagree. The voxel format allows
// 256 ids, but the shader's uniform arrays stop here: an id past it renders as the last slot.
inline constexpr int MATERIAL_SLOTS = 32;
} // namespace dkv

// One entry of a VoxelMaterialSet. hardness: erase power needed, 255 = unbreakable. The two colours are a tint
// ramp over `albedo`; set both to white to show a texture unmodified.
class VoxelMaterialDef : public Resource {
	GDCLASS(VoxelMaterialDef, Resource)

	String name;
	Color color_a = Color(0.5f, 0.5f, 0.5f);
	Color color_b = Color(0.6f, 0.6f, 0.6f);
	float pattern_scale = 0.3f; // tiles per metre
	float roughness = 0.9f;
	float metallic = 0.0f;
	float emission = 0.0f;
	int hardness = 0;
	int inner_material = -1; // id a dig turns this material into (its broken inside); -1 = stays itself
	Ref<Texture2D> albedo; // null = the built-in grain
	Ref<Texture2D> normal; // null = flat
	Ref<Texture2D> roughness_map; // null = 1.0, so the scalar `roughness` alone applies
	Ref<Texture2D> ao_map; // null = 1.0, so the baked voxel AO alone applies
	float heat_capacity = 1.0f;
	float thermal_conductivity = 0.0f;
	float electrical_resistivity = -1.0f;
	float rest_temperature = 0.0f;
	bool rest_temperature_enabled = false;
	float ignition_temperature = 0.0f;
	bool ignition_temperature_enabled = false;
	float burn_duration = 0.0f;
	float burn_temperature = 0.0f;
	float fire_spread = 0.0f;
	int burnt_material = -1;
	float melt_temperature = 0.0f;
	bool melt_temperature_enabled = false;
	int melted_material = -1;
	float freeze_temperature = 0.0f;
	bool freeze_temperature_enabled = false;
	int frozen_material = -1;
	// What a body made of it weighs and how it slides, and how it breaks: see VoxelFragment::get_mass and friends.
	float density = 600.0f; // kg/m3
	float friction = 1.0f;
	float bounce = 0.0f;
	float shatter_impulse = 0.0f; // N*s of a blow (impact()) that shatters it; 0 = never
	float shatter_radius = 2.0f; // metres of connected material that go with it
	float explosion_radius = 0.0f; // metres; above 0 a cell that burns out explodes, burn_duration being its fuse
	int explosion_power = 2; // dig power of that explosion
	bool liquid = false; // the set's water: its index is the world's water id (at most one per set)

public:
	void set_name(const String &p_name) { name = p_name; emit_changed(); }
	String get_name() const { return name; }
	// Chemistry. Every default is inert, so a material set that names no chemistry behaves exactly as it did
	// before chemistry. A threshold starts disabled: setting its value turns it on, `chem_*_enabled` turns it
	// off again (the core reads a disabled threshold as NaN). electrical_resistivity -1 = an insulator (INF).
	void set_heat_capacity(float v) { heat_capacity = v; emit_changed(); }
	float get_heat_capacity() const { return heat_capacity; }
	void set_thermal_conductivity(float v) { thermal_conductivity = v; emit_changed(); }
	float get_thermal_conductivity() const { return thermal_conductivity; }
	void set_electrical_resistivity(float v) { electrical_resistivity = v; emit_changed(); }
	float get_electrical_resistivity() const { return electrical_resistivity; }
	void set_rest_temperature(float v) { rest_temperature = v; rest_temperature_enabled = true; emit_changed(); }
	float get_rest_temperature() const { return rest_temperature; }
	void set_rest_temperature_enabled(bool v) { rest_temperature_enabled = v; emit_changed(); }
	bool get_rest_temperature_enabled() const { return rest_temperature_enabled; }
	void set_ignition_temperature(float v) { ignition_temperature = v; ignition_temperature_enabled = true; emit_changed(); }
	float get_ignition_temperature() const { return ignition_temperature; }
	void set_ignition_temperature_enabled(bool v) { ignition_temperature_enabled = v; emit_changed(); }
	bool get_ignition_temperature_enabled() const { return ignition_temperature_enabled; }
	void set_burn_duration(float v) { burn_duration = v; emit_changed(); }
	float get_burn_duration() const { return burn_duration; }
	void set_burn_temperature(float v) { burn_temperature = v; emit_changed(); }
	float get_burn_temperature() const { return burn_temperature; }
	void set_fire_spread(float v) { fire_spread = v; emit_changed(); }
	float get_fire_spread() const { return fire_spread; }
	void set_burnt_material(int v) { burnt_material = CLAMP(v, -1, 255); emit_changed(); }
	int get_burnt_material() const { return burnt_material; }
	void set_melt_temperature(float v) { melt_temperature = v; melt_temperature_enabled = true; emit_changed(); }
	float get_melt_temperature() const { return melt_temperature; }
	void set_melt_temperature_enabled(bool v) { melt_temperature_enabled = v; emit_changed(); }
	bool get_melt_temperature_enabled() const { return melt_temperature_enabled; }
	void set_melted_material(int v) { melted_material = CLAMP(v, -1, 255); emit_changed(); }
	int get_melted_material() const { return melted_material; }
	void set_freeze_temperature(float v) { freeze_temperature = v; freeze_temperature_enabled = true; emit_changed(); }
	float get_freeze_temperature() const { return freeze_temperature; }
	void set_freeze_temperature_enabled(bool v) { freeze_temperature_enabled = v; emit_changed(); }
	bool get_freeze_temperature_enabled() const { return freeze_temperature_enabled; }
	void set_frozen_material(int v) { frozen_material = CLAMP(v, -1, 255); emit_changed(); }
	int get_frozen_material() const { return frozen_material; }
	void set_color_a(const Color &p_color) { color_a = p_color; emit_changed(); }
	Color get_color_a() const { return color_a; }
	void set_color_b(const Color &p_color) { color_b = p_color; emit_changed(); }
	Color get_color_b() const { return color_b; }
	void set_pattern_scale(float p_scale) { pattern_scale = p_scale; emit_changed(); }
	float get_pattern_scale() const { return pattern_scale; }
	void set_roughness(float p_roughness) { roughness = p_roughness; emit_changed(); }
	float get_roughness() const { return roughness; }
	void set_metallic(float p_metallic) { metallic = p_metallic; emit_changed(); }
	float get_metallic() const { return metallic; }
	void set_emission(float p_emission) { emission = p_emission; emit_changed(); }
	float get_emission() const { return emission; }
	void set_density(float v) { density = MAX(v, 0.001f); emit_changed(); }
	float get_density() const { return density; }
	void set_friction(float v) { friction = MAX(v, 0.0f); emit_changed(); }
	float get_friction() const { return friction; }
	void set_bounce(float v) { bounce = CLAMP(v, 0.0f, 1.0f); emit_changed(); }
	float get_bounce() const { return bounce; }
	void set_shatter_impulse(float v) { shatter_impulse = MAX(v, 0.0f); emit_changed(); }
	float get_shatter_impulse() const { return shatter_impulse; }
	void set_shatter_radius(float v) { shatter_radius = CLAMP(v, 0.0f, 8.0f); emit_changed(); }
	float get_shatter_radius() const { return shatter_radius; }
	void set_explosion_radius(float v) { explosion_radius = CLAMP(v, 0.0f, 16.0f); emit_changed(); }
	float get_explosion_radius() const { return explosion_radius; }
	void set_explosion_power(int v) { explosion_power = CLAMP(v, 0, 255); emit_changed(); }
	int get_explosion_power() const { return explosion_power; }
	void set_liquid(bool v) { liquid = v; emit_changed(); }
	bool get_liquid() const { return liquid; }
	void set_hardness(int p_hardness) { hardness = CLAMP(p_hardness, 0, 255); emit_changed(); }
	int get_hardness() const { return hardness; }
	void set_inner_material(int p_id) { inner_material = CLAMP(p_id, -1, 255); emit_changed(); }
	int get_inner_material() const { return inner_material; }
	void set_albedo(const Ref<Texture2D> &p_texture) { albedo = p_texture; emit_changed(); }
	Ref<Texture2D> get_albedo() const { return albedo; }
	void set_normal(const Ref<Texture2D> &p_texture) { normal = p_texture; emit_changed(); }
	Ref<Texture2D> get_normal() const { return normal; }
	void set_roughness_map(const Ref<Texture2D> &p_texture) { roughness_map = p_texture; emit_changed(); }
	Ref<Texture2D> get_roughness_map() const { return roughness_map; }
	void set_ao_map(const Ref<Texture2D> &p_texture) { ao_map = p_texture; emit_changed(); }
	Ref<Texture2D> get_ao_map() const { return ao_map; }

protected:
	static void _bind_methods();
};

// Index = material id. Missing ids read as entry 0. Re-emits its defs' `changed`, so a VoxelWorld holding the
// set re-packs when any entry is edited in place.
class VoxelMaterialSet : public Resource {
	GDCLASS(VoxelMaterialSet, Resource)

	TypedArray<VoxelMaterialDef> materials;

	void _def_changed() { emit_changed(); }

public:
	void set_materials(const TypedArray<VoxelMaterialDef> &p_materials);
	TypedArray<VoxelMaterialDef> get_materials() const { return materials; }

protected:
	static void _bind_methods();
};

namespace dkv {

// Def for a material id: entry `id` if the set has one, else entry 0 (a non-empty set), else a default grey
// zero-hardness def.
Ref<VoxelMaterialDef> material_def(const Ref<VoxelMaterialSet> &set, int id);
// Copies the set's hardness and inner-material tables, and the world's expose_inner flag, into the volume. Sets the
// water id (the first liquid def; a second is reported and ignored) on every volume and the Sim, remeshing all
// loaded chunks when it changed.
void apply_material_rules(WorldState &st);
// Copies the set's chemistry properties into the chemistry Sim's props (through ChemState: the Sim is the
// chemistry thread's). Inert defaults for every entry, as if no set named chemistry at all.
void apply_chem_props(WorldState &st);
// Packs each of albedo, normal, roughness and AO into one Texture2DArray (layer = material id) and pushes every
// uniform the terrain shader reads: albedo_tex, normal_tex, roughness_tex, ao_tex, color_a, color_b, params.
void apply_material_set(WorldState &st);
// Pushes the chemistry snapshot cube and its world-space corner/size to `material` and the fragment material.
// Called by apply_material_set() too, so a material set after the cube exists still samples it.
void push_chemistry_params(WorldState &st);

} // namespace dkv
