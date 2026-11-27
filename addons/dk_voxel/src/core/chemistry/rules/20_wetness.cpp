#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/chemistry/sim.h"

#include <algorithm>
#include <cmath>

using namespace dkv::chem;

// Wetness, 0..1. The field's own relax (0.05/s, applied by 10_temperature) is the base drying; this rule adds
// the part heat drives and spends heat on it, which is why wet wood takes longer to catch.
static const float BOIL_TEMPERATURE = 100;   // C; a wet cell cannot go above this
static const float HEAT_DRY_RATE = 0.05f;    // extra drying per second, at DRY_HEAT_SPAN above ambient
static const float DRY_HEAT_SPAN = 50;       // C above ambient for the full extra rate
static const float DRY_PER_DEGREE = 0.002f;  // wetness boiled away per degree above BOIL_TEMPERATURE

DKV_CHEM_FIELD(wetness, 0.05f, 0.001f, nullptr, nullptr);

DKV_CHEM_RULE(drying) {
	const float ambient = sim.world.ambient;
	sim.each_active([&](Sim::Cell &c) {
		const float w = c.v[F_wetness];
		if (w <= 0) return;
		float temp = sim.absolute(c, F_temperature), dry = 0;
		if (temp > BOIL_TEMPERATURE) { // the heat above boiling goes into the water, not into the voxel
			dry = std::min(w, DRY_PER_DEGREE * (temp - BOIL_TEMPERATURE));
			sim.set_absolute(c, F_temperature, BOIL_TEMPERATURE);
			temp = BOIL_TEMPERATURE;
		}
		const float extra = HEAT_DRY_RATE * std::max(0.0f, temp - ambient) / DRY_HEAT_SPAN;
		c.v[F_wetness] = std::max(0.0f, (w - dry) * std::exp(-extra * dt));
	});
}

// Soaking: an active cell that is water, or that has a water voxel among its 6 neighbours, is wet through, so
// fire's WET_OUT stops it at the shore and under water. Only while another field is stirred: pinning wetness on
// a cell otherwise at rest would keep it active forever, so once the rest settles its wetness relaxes away too.
DKV_CHEM_RULE(soak) {
	if (sim.water_id < 0) return;
	static const int N[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
	sim.each_active([&](Sim::Cell &c) {
		bool stirred = false;
		for (int f = 0; f < FIELD_COUNT && !stirred; f++) stirred = f != F_wetness && std::fabs(c.v[f]) >= FIELDS[f]->epsilon;
		if (!stirred) return;
		bool wet = sim.water_at(c.x, c.y, c.z);
		for (int i = 0; i < 6 && !wet; i++) wet = sim.water_at(c.x + N[i][0], c.y + N[i][1], c.z + N[i][2]);
		if (wet) c.v[F_wetness] = 1;
	});
}
