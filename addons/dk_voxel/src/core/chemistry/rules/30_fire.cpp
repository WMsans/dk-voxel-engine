#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/chemistry/sim.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

using namespace dkv::chem;

// Fire. A burning cell pulls its own temperature to burn_temperature and radiates to its neighbours. Its
// fire_strength is the spread budget it carries, and the field's relax (0.5/s, applied by 10_temperature)
// spends it: that, times fire_spread, is what stops a fire on its own. A cell ignites only when a burning cell
// offered it enough strength, so an element that is merely hot never lights anything.
static const float MIN_STRENGTH = 0.1f;   // an offer below this never ignites
static const float RADIANT_REACH = 1.5f;  // cells
// The plan's 0.8/s cannot climb a 1x1 column 20 cells before fire_strength falls below MIN_STRENGTH
// (it stops at 7), because the field's own 0.5/s relax spends the budget in 4.6 s. 8/s is the measured
// value that burns the column to the top; it keeps a grass fire at ~9 m, well inside its 15 m bar.
static const float RADIANT_RATE = 8.0f;   // per second, times the burning cell's fire_strength
static const float BURN_HEAT_RATE = 2.0f; // per second, pull toward burn_temperature
static const float WET_IGNITION = 0.3f;   // wetter than this never ignites
static const float WET_OUT = 0.5f;        // wetter than this puts a burning cell out

DKV_CHEM_FIELD(burn, 0, 0.001f, nullptr, nullptr);
DKV_CHEM_FIELD(fire_strength, 0.5f, 0.001f, nullptr, nullptr);

// Every offset within RADIANT_REACH cells, plus one extra cell straight up: fire climbs faster than it spreads.
static const std::vector<std::array<int, 3>> RADIANT = [] {
	std::vector<std::array<int, 3>> v;
	for (int z = -1; z <= 1; z++)
		for (int y = -1; y <= 1; y++)
			for (int x = -1; x <= 1; x++) {
				const int d2 = x * x + y * y + z * z;
				if (d2 == 0 || d2 > RADIANT_REACH * RADIANT_REACH) continue;
				v.push_back({x, y, z});
			}
	v.push_back({0, 2, 0});
	return v;
}();

DKV_CHEM_RULE(fire) {
	sim.each_active([&](Sim::Cell &c) {
		const MaterialProps &p = c.p;
		float &burn = c.v[F_burn];
		if (burn > 0) {
			if (c.v[F_wetness] > WET_OUT) {
				burn = 0; // too wet to keep burning; the cell stays, and so does its material
				return;
			}
			const float t = sim.absolute(c, F_temperature);
			sim.set_absolute(c, F_temperature, t + (p.burn_temperature - t) * std::min(1.0f, BURN_HEAT_RATE * dt));
			const float strength = c.v[F_fire_strength];
			for (const std::array<int, 3> &d : RADIANT) {
				Sim::Cell *n = sim.neighbor(c, d[0], d[1], d[2]);
				if (!n) continue; // air holds no state, so fire crosses a gap only by heat, not by offer
				if (!n->v) {
					sim.activate(n->x, n->y, n->z); // the offer matters: give it storage
					n = sim.neighbor(c, d[0], d[1], d[2]);
					if (!n || !n->v) continue;
				}
				const float nt = sim.absolute(*n, F_temperature);
				sim.set_absolute(*n, F_temperature, nt + (p.burn_temperature - nt) * std::min(1.0f, RADIANT_RATE * strength * dt));
				if (n->v[F_burn] <= 0) n->v[F_fire_strength] = std::max(n->v[F_fire_strength], strength);
			}
			burn -= dt;
			if (burn <= 0) sim.transition(c, p.burnt_material); // this tick's pass: the cell keeps its state
			return;
		}
		// Not burning: the strongest offer it received is an element's fire_strength or a burning neighbour's.
		// ponytail: hot non-burning sources never ignite; give them an offer if lava or hot metal should.
		const float offer = c.v[F_fire_strength];
		if (std::isnan(p.ignition_temperature) || offer < MIN_STRENGTH) return;
		if (c.v[F_wetness] >= WET_IGNITION) return;
		if (sim.absolute(c, F_temperature) < p.ignition_temperature) return;
		burn = p.burn_duration;
		c.v[F_fire_strength] = offer * p.fire_spread;
	});
}
