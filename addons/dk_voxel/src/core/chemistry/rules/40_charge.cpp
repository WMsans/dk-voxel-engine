#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/chemistry/sim.h"

#include <algorithm>
#include <cmath>
#include <vector>

using namespace dkv::chem;

// Charge. It does not diffuse: each tick runs world.charge_speed sweeps, and one sweep carries the front one
// cell further, so a strike runs a vein at a visible speed instead of a cell per tick. The field's own relax
// (5/s, applied by 10_temperature) is the decay.
static const float MIN_CHARGE = 0.05f;      // a cell below this neither spreads nor receives
static const float WET_RESISTIVITY = 5.0f;  // a wet cell conducts at least this well
static const float CONDUCTS_BELOW = 10.0f;  // resistivity under this conducts
static const float ATTENUATION = 0.1f;      // offer = charge * exp(-ATTENUATION * r_eff)
static const float JOULE_RATE = 40.0f;      // per second, times charge * min(r_eff, 100)
static const float JOULE_LIMIT = 100.0f;    // an insulator does not heat without bound
static const float OFFER_CHARGE = 0.5f;     // charged above this, a cell offers fire_strength 1

DKV_CHEM_FIELD(charge, 5.0f, 0.01f, nullptr, nullptr);

// A wet cell conducts whatever its material: moisture is the path, which is why rain makes a strike travel.
static float resistivity(const MaterialProps &p, float wetness) {
	const float r = p.electrical_resistivity * (1.0f - 0.9f * wetness);
	return wetness > 0 ? std::min(r, WET_RESISTIVITY) : r;
}

DKV_CHEM_RULE(charge) {
	static const int N[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
	// Each sweep reads the values the previous sweep left and applies its writes after the pass, so a sweep
	// advances the front exactly one cell. A pointer into a chunk's array survives activation: chunks are
	// heap-allocated once and never moved.
	struct Write {
		float *v;
		float q;
	};
	std::vector<Write> writes;
	for (int sweep = 0; sweep < (int)sim.world.charge_speed; sweep++) {
		writes.clear();
		sim.each_active([&](Sim::Cell &c) {
			const float own = c.v[F_charge];
			if (own <= MIN_CHARGE) return;
			for (const auto &d : N) {
				Sim::Cell *n = sim.neighbor(c, d[0], d[1], d[2]);
				if (!n) continue; // air carries no charge
				// The front stops at the chemistry distance: a cell outside every zone is never visited again, so
				// it would hold the charge this write gave it and heat up whenever a viewer's zone later reached it.
				if (!sim.in_zone(n->x, n->y, n->z)) continue;
				const float r = resistivity(n->p, n->v ? n->v[F_wetness] : 0.0f);
				if (!(r < CONDUCTS_BELOW)) continue;
				const float have = n->v ? n->v[F_charge] : 0.0f;
				const float offer = own * std::exp(-ATTENUATION * r);
				if (offer < MIN_CHARGE || offer <= have) continue;
				if (!n->v) {
					sim.activate(n->x, n->y, n->z); // the offer matters: give it storage
					n = sim.neighbor(c, d[0], d[1], d[2]);
					if (!n || !n->v) continue;
				}
				writes.push_back({n->v, offer});
			}
		});
		for (const Write &w : writes) w.v[F_charge] = std::max(w.v[F_charge], w.q);
	}
	// Joule heating and the fire offer are per tick, not per sweep. The offer is this cell's own write; fire
	// reads it next tick, after heat has been added here.
	sim.each_active([&](Sim::Cell &c) {
		const float q = c.v[F_charge];
		if (q <= 0) return;
		const float r = std::min(resistivity(c.p, c.v[F_wetness]), JOULE_LIMIT);
		sim.set_absolute(c, F_temperature, sim.absolute(c, F_temperature) + q * r * JOULE_RATE * dt);
		if (q > OFFER_CHARGE) c.v[F_fire_strength] = std::max(c.v[F_fire_strength], 1.0f);
	});
}
