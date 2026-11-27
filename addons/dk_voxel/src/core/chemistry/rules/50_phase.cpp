#include "chem_registry.gen.h"
#include "core/chemistry/chem.h"
#include "core/chemistry/sim.h"

#include <cmath>

using namespace dkv::chem;

// Melt and freeze: a cell whose absolute temperature crosses a threshold becomes its target material, or is
// removed when that material is REMOVE. An unset threshold (NaN) never fires, so inert materials stay inert.
DKV_CHEM_RULE(phase) {
	sim.each_active([&](Sim::Cell &c) {
		const MaterialProps &p = c.p;
		const float t = sim.absolute(c, F_temperature);
		if (!std::isnan(p.melt_temperature) && t >= p.melt_temperature && p.melted_material != c.material) {
			sim.transition(c, p.melted_material);
			return;
		}
		if (!std::isnan(p.freeze_temperature) && t <= p.freeze_temperature && p.frozen_material != c.material)
			sim.transition(c, p.frozen_material);
	});
}
