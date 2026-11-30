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

// A cell's hash key, shared by the Sim's storage and the snapshot's sparse cells.
inline uint64_t cell_key(int x, int y, int z) {
	const uint64_t ox = (uint64_t)(uint32_t)(x + (1 << 20)) & 0x1fffff;
	const uint64_t oy = (uint64_t)(uint32_t)(y + (1 << 20)) & 0x1fffff;
	const uint64_t oz = (uint64_t)(uint32_t)(z + (1 << 20)) & 0x1fffff;
	return ox | oy << 21 | oz << 42;
}

// Real time since the last tick, limited to [0, 2 * period] so a hitch loses time rather than blowing up rules.
inline float tick_dt(double elapsed, double period) {
	if (!(elapsed > 0.0) || !(period > 0.0)) return 0.0f;
	const double cap = 2.0 * period;
	return (float)(elapsed < cap ? elapsed : cap);
}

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
	bool explosive = false; // a cell that burns out goes off instead of leaving burnt_material
};

struct World {
	float ambient = 20, charge_speed = 8;
	size_t cell_cap = 200000;
};

// Fire's ignition gate, shared by cells and whole bodies: a fragment must light exactly where the terrain it
// came from would. Kept here because 30_fire.cpp and the body stage in sim.cpp must not drift apart.
constexpr float MIN_OFFER = 0.1f;    // an offer below this never ignites
constexpr float WET_IGNITION = 0.3f; // wetter than this never ignites
constexpr float WET_OUT = 0.5f;      // wetter than this puts a burning cell or body out

inline bool ignites(const MaterialProps &p, float offer, float wetness, float temperature) {
	return !std::isnan(p.ignition_temperature) && offer >= MIN_OFFER && wetness < WET_IGNITION &&
			temperature >= p.ignition_temperature;
}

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
	bool exploded = false; // an explosive cell's fuse (burn_duration) ran out
};

// One cell as a contact rule sees it: its material, its deviations (null = at rest) and its rest values, so
// a rule can work in absolute values without asking the Sim. `p` refers to the owning Sim's props table.
struct ContactCell {
	const MaterialProps &p;
	const float *v;
	float rest[FIELD_COUNT];
};

// The writes a contact rule makes into the target cell. Pulls accumulate as fractions of the gap; a total
// above 1 is scaled back, so several sources share the approach instead of stacking past the target.
struct ContactOut {
	float wsum[FIELD_COUNT] = {};  // sum of fraction * target deviation
	float frac[FIELD_COUNT] = {};  // sum of fractions
	float raised[FIELD_COUNT] = {}; // max raise
	void pull(FieldId f, float target_deviation, float fraction) {
		if (!(fraction > 0)) return;
		wsum[f] += target_deviation * fraction;
		frac[f] += fraction;
	}
	void raise(FieldId f, float deviation) { if (deviation > raised[f]) raised[f] = deviation; }
	void clear() {
		for (int f = 0; f < FIELD_COUNT; f++) wsum[f] = frac[f] = raised[f] = 0;
	}
};

struct ContactDef {
	const char *name;
	int passes;
	void (*pair)(const ContactCell &from, const ContactCell &to, ContactOut &out, float dt);
	void (*after)(Sim &, float dt); // run after each pass on sims that received something; may be null
	// Whether a source cell with these deviations can give anything, so a pair of bodies with none is skipped: no
	// charge anywhere costs no charge pass. May be null: every active cell can. `pair` must write nothing without one.
	bool (*source)(const float *v) = nullptr;
};

} // namespace dkv::chem

#define DKV_CHEM_FIELD(id, ...) extern const ::dkv::chem::FieldDef chem_field_##id; const ::dkv::chem::FieldDef chem_field_##id{#id, __VA_ARGS__}
#define DKV_CHEM_RULE(id) void chem_rule_##id(::dkv::chem::Sim &sim, float dt)
#define DKV_CHEM_CONTACT(id, ...) extern const ::dkv::chem::ContactDef chem_contact_##id; const ::dkv::chem::ContactDef chem_contact_##id{#id, __VA_ARGS__}
