#pragma once
#include "chem_registry.gen.h"
#include "core/voxel_types.h"

#include <cmath>
#include <cstddef>
#include <cstdint>

namespace dkv::chem {

struct MaterialProps;
struct World;
class Sim;

struct FieldDef {
	const char *name;
	float relax;                                          // per second, deviation *= exp(-relax*dt)
	float epsilon;                                        // |deviation| below this = at rest
	float (*rest)(const MaterialProps &, const World &);  // nullptr = 0
	float (*conductance)(const MaterialProps &);          // nullptr = does not conduct
};

using RuleFn = void (*)(Sim &, float dt);

struct RuleDef {
	const char *name;
	RuleFn fn;
};

extern const FieldDef *const FIELDS[];  // generated, index = FieldId
extern const RuleDef RULES[];           // generated, file-name order
extern const int RULE_COUNT;

constexpr int16_t REMOVE = -1;

// Inert defaults: a material set that names no properties behaves exactly as it did before chemistry.
struct MaterialProps {
	float heat_capacity = 1, thermal_conductivity = 0, electrical_resistivity = INFINITY;
	float rest_temperature = NAN; // NaN = World::ambient
	float ignition_temperature = NAN, burn_duration = 0, burn_temperature = 0, fire_spread = 0;
	int16_t burnt_material = REMOVE;
	float melt_temperature = NAN;
	int16_t melted_material = REMOVE;
	float freeze_temperature = NAN;
	int16_t frozen_material = REMOVE;
};

struct World {
	float ambient = 20, charge_speed = 8;
	size_t cell_cap = 200000;
};

struct Zone {
	Vec3 center; // volume space, metres
	float radius;
};

// A shape that drives one set of fields, e.g. a torch: solid cells whose centre is inside it are pulled
// towards `target` (absolute values) by `rate` per second. `life` is seconds left; it is removed at 0.
struct Element {
	Shape shape;
	Vec3 center, half;
	float basis[9];
	float target[FIELD_COUNT];
	uint64_t mask; // bit f = write field f
	float rate, life;
};

struct CellChange {
	int x, y, z;
	uint8_t from;
	int16_t to; // REMOVE or a material id
};

} // namespace dkv::chem

#define DKV_CHEM_FIELD(id, ...) extern const ::dkv::chem::FieldDef chem_field_##id; const ::dkv::chem::FieldDef chem_field_##id{#id, __VA_ARGS__}
#define DKV_CHEM_RULE(id) void chem_rule_##id(::dkv::chem::Sim &sim, float dt)
