#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/chemistry/sim.h"

#include <algorithm>
#include <cmath>

using namespace dkv::chem;

static float temp_rest(const dkv::chem::MaterialProps &p, const dkv::chem::World &w) {
	return std::isnan(p.rest_temperature) ? w.ambient : p.rest_temperature;
}

static float temp_conductance(const dkv::chem::MaterialProps &p) {
	return p.thermal_conductivity;
}

DKV_CHEM_FIELD(temperature, 0.05f, 0.5f, temp_rest, temp_conductance);

// Contact conduction between touching cells: the target is pulled toward the source's deviation by the same
// fraction the cell rule uses, so two equal cubes exchange heat symmetrically (both directions read the old
// values, and the writes are applied together).
static void temperature_pair(const ContactCell &from, const ContactCell &to, ContactOut &out, float dt) {
	if (!(from.p.heat_capacity > 0) || !(to.p.heat_capacity > 0)) return;
	const float k = std::min(temp_conductance(from.p), temp_conductance(to.p)) * dt;
	const float cap = to.p.heat_capacity;
	out.pull(F_temperature, from.v ? from.v[F_temperature] : 0.0f, std::min(k, cap / 6) / cap);
}

DKV_CHEM_CONTACT(temperature, 1, temperature_pair, nullptr);

// Conduction and relaxation, for every field that has a conductance. Flows are differences of deviations, so
// two materials resting at different temperatures exchange nothing; a neighbour without state reads as 0.
DKV_CHEM_RULE(conduction) {
	static const int N[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
	for (int f = 0; f < FIELD_COUNT; f++) {
		const FieldDef &fd = *FIELDS[f];
		if (fd.conductance) {
			sim.each_active([&](Sim::Cell &a) {
				if (!(a.p.heat_capacity > 0)) return;
				for (const auto &d : N) {
					Sim::Cell *b = sim.neighbor(a, d[0], d[1], d[2]);
					if (!b || !(b->p.heat_capacity > 0)) continue;
					const float k = std::min(fd.conductance(a.p), fd.conductance(b->p)) * dt;
					const float vb = b->v ? b->v[f] : 0.0f;
					*a.dv += std::min(k, a.p.heat_capacity / 6) * (vb - a.v[f]) / a.p.heat_capacity;
					if (b->v) continue; // an active neighbour accounts for this pair on its own turn
					const float into_b = std::min(k, b->p.heat_capacity / 6) * (a.v[f] - vb) / b->p.heat_capacity;
					if (std::fabs(into_b) <= fd.epsilon) continue;
					if (!sim.in_zone(b->x, b->y, b->z)) continue; // an out-of-zone cell is never visited again
					sim.activate(b->x, b->y, b->z); // the flow matters: give it storage, seeded with that flow
					b = sim.neighbor(a, d[0], d[1], d[2]);
					if (b && b->dv) *b->dv += into_b;
				}
			});
			sim.each_active([&](Sim::Cell &a) {
				a.v[f] += *a.dv;
				*a.dv = 0;
			});
		}
		const float keep = std::exp(-fd.relax * dt);
		sim.each_active([&](Sim::Cell &a) { a.v[f] *= keep; });
	}
}
