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

// One tick's sweeps: each reads the values the previous sweep left and applies its writes after the pass, so
// a sweep advances the front exactly one cell. Shared by the rule and the contact pass's after().
static void charge_sweep(Sim &sim) {
	static const int N[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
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
		if (writes.empty()) return; // nothing moved, so no later sweep will move anything
		for (const Write &w : writes) w.v[F_charge] = std::max(w.v[F_charge], w.q);
	}
}

DKV_CHEM_RULE(charge) {
	charge_sweep(sim);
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

// Contact charge: the same offer formula as a sweep, one hop across the contact. The target's after() sweep
// then carries it through the target's own cells, so a chain of bars advances several bars per tick.
static void charge_pair(const ContactCell &from, const ContactCell &to, ContactOut &out, float) {
	const float own = from.v ? from.v[F_charge] : 0.0f;
	if (own <= MIN_CHARGE) return;
	const float r = resistivity(to.p, to.v ? to.v[F_wetness] : 0.0f);
	if (!(r < CONDUCTS_BELOW)) return;
	const float offer = own * std::exp(-ATTENUATION * r);
	if (offer < MIN_CHARGE) return;
	out.raise(F_charge, offer);
}

static void charge_after(Sim &sim, float) { charge_sweep(sim); }

static bool charge_source(const float *v) { return v[F_charge] > MIN_CHARGE; }

DKV_CHEM_CONTACT(charge, 4, charge_pair, charge_after, charge_source);
