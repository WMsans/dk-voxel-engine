// The chemistry thread and the snapshot handoff. See voxel_chemistry.h for the shape of the data.
#include "voxel_chemistry.h"

#include "core/chemistry/sim.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace dkv {

ChemState::ChemState() = default;
ChemState::~ChemState() { stop(); }

void ChemState::copy_props(const WorldProps &wp) {
	for (int i = 0; i < 256; i++) sim->props[i] = wp.props[i];
	sim->world.ambient = wp.ambient;
	sim->world.charge_speed = wp.charge_speed;
	sim->water_id = wp.water_id;
}

void ChemState::start(const Volume &v, uint64_t g) {
	stop();
	sim = std::make_unique<chem::Sim>(v.cell);
	copy_props(props);
	{
		std::lock_guard lk(m);
		vol = &v;
		gen = g;
		cell = v.cell;
		quit = false;
		fresh = false;
		props_dirty = false;
		zones.clear();
	}
	latest = Snapshot(); // the old world's texture and burning points are gone
	pending.clear();
	gathered.clear();
	remesh.clear();
	remesh_set.clear();
	apply_t = 0.0f;
	for (int i = 0; i < 3; i++) drain_min[i] = drain_max[i] = drain_cmin[i] = drain_cmax[i] = 0;
	drain_have = false;
	drain_chunk_have = false;
	drain_changed = false;
	for (float &v : drain_removed) v = 0.0f;
	thread = std::thread([this] { run(); });
}

void ChemState::stop() {
	{
		std::lock_guard lk(m);
		quit = true;
	}
	cv.notify_all();
	if (thread.joinable()) thread.join();
	sim.reset(); // the thread is joined, so nothing reads it any more
	vol = nullptr;
}

void ChemState::set_rate(float hz) {
	std::lock_guard lk(m);
	rate = std::min(60.0f, std::max(0.1f, hz)); // above 60 Hz the thread busy-loops the cube hash and upload
}

void ChemState::set_zones(const std::vector<chem::Zone> &v) {
	std::lock_guard lk(m);
	zones = v;
}

void ChemState::mark_props() {
	std::lock_guard lk(m);
	queued_props = props;
	props_dirty = true;
}

void ChemState::set_material_props(const chem::MaterialProps table[256]) {
	for (int i = 0; i < 256; i++) props.props[i] = table[i];
	mark_props();
}

void ChemState::set_ambient(float v) {
	props.ambient = v;
	mark_props();
}

void ChemState::set_charge_speed(float v) {
	props.charge_speed = v;
	mark_props();
}

int ChemState::add_element(const chem::Element &e) {
	const int id = next_element++;
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::ADD_ELEMENT;
	o.gen = gen;
	o.id = id;
	o.element = e;
	ops.push_back(o);
	return id;
}

void ChemState::move_element(int id, const Vec3 &center, const float basis[9]) {
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::MOVE_ELEMENT;
	o.gen = gen;
	o.id = id;
	o.center = center;
	for (int i = 0; i < 9; i++) o.basis[i] = basis[i];
	ops.push_back(o);
}

void ChemState::remove_element(int id) {
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::REMOVE_ELEMENT;
	o.gen = gen;
	o.id = id;
	ops.push_back(o);
}

int ChemState::add_body(uint8_t material, const Vec3 &center, float radius, const float init[chem::FIELD_COUNT]) {
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::ADD_BODY;
	o.gen = gen;
	o.id = next_body++;
	o.material = material;
	o.center = center;
	o.radius = radius;
	for (int f = 0; f < chem::FIELD_COUNT; f++) o.init[f] = init[f];
	ops.push_back(o);
	return o.id;
}

void ChemState::move_body(int id, const Vec3 &center) {
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::MOVE_BODY;
	o.gen = gen;
	o.id = id;
	o.center = center;
	ops.push_back(o);
}

void ChemState::remove_body(int id) {
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::REMOVE_BODY;
	o.gen = gen;
	o.id = id;
	ops.push_back(o);
}

bool ChemState::take(uint64_t g) {
	std::lock_guard lk(m);
	if (!fresh) return false;
	std::swap(published, latest);
	fresh = false;
	if (latest.gen == g) return true;
	// A tick from the world reset() dropped: none of it may reach the new volume (Review Focus 2).
	latest.changes.clear();
	latest.burning.clear();
	latest.bodies.clear();
	latest.burned_out.clear();
	latest.tex.clear();
	latest.tex_side = 0;
	return false;
}

void ChemState::apply(const Op &o) {
	switch (o.kind) {
	case Op::ADD_ELEMENT: sim->add_element(o.element, o.id); break;
	case Op::MOVE_ELEMENT: sim->move_element(o.id, o.center, o.basis); break;
	case Op::REMOVE_ELEMENT: sim->remove_element(o.id); break;
	case Op::ADD_BODY: sim->add_body(o.material, o.center, o.radius, o.init, o.id); break;
	case Op::MOVE_BODY: sim->move_body(o.id, o.center); break;
	case Op::REMOVE_BODY: sim->remove_body(o.id); break;
	}
}

void ChemState::fill_snapshot(uint64_t g, const std::vector<chem::Zone> &zn) {
	scratch.gen = g;
	// Burned-out bodies are taken, not reported twice: their ids go out and they leave the sim.
	scratch.burned_out = sim->take_burned_out();
	for (const auto &kv : sim->all_bodies()) {
		BodyOut b;
		b.id = kv.first;
		for (int f = 0; f < chem::FIELD_COUNT; f++) b.v[f] = kv.second.v[f];
		b.burning = kv.second.v[chem::F_burn] > 0;
		scratch.bodies.push_back(b);
	}
	if (zn.empty()) { // nobody is watching: no cube, so every query reads rest values
		scratch.tex.clear();
		scratch.tex_side = 0;
		return;
	}
	// One cube, around the viewer nearest the world origin (zones are volume space): with two viewers the first
	// one in the group is not the one the queries are about. Its side comes from the largest chemistry_distance
	// across the zones, so a second viewer's larger zone is never clipped.
	// ponytail: one cube; one per viewer if split-screen arrives.
	const chem::Zone *zone = &zn.front();
	float max_radius = 0.0f;
	for (const chem::Zone &z : zn) {
		if (z.center.len() < zone->center.len()) zone = &z;
		max_radius = std::max(max_radius, z.radius);
	}
	const int side = std::min(128, (int)std::ceil(2.0f * max_radius / cell) + 2);
	int lo[3];
	for (int i = 0; i < 3; i++) lo[i] = (int)std::floor(zone->center[i] / cell - side * 0.5f);
	scratch.tex_origin = Vector3i(lo[0], lo[1], lo[2]);
	scratch.tex_side = side;
	scratch.tex.resize((size_t)side * side * side * 4);
	const chem::World &w = sim->world;
	// Rest values depend on the material only, so one table per snapshot does for the whole cube. Most cells
	// have no state at all: their texel is the material's rest texel, a 4-byte copy.
	uint8_t rest_tex[256][4];
	float rest[256][chem::FIELD_COUNT];
	for (int m = 0; m < 256; m++) {
		float *r = rest[m];
		for (int f = 0; f < chem::FIELD_COUNT; f++) r[f] = chem::FIELDS[f]->rest ? chem::FIELDS[f]->rest(sim->props[m], w) : 0.0f;
		rest_tex[m][0] = chem_tex::temperature(r[chem::F_temperature]);
		rest_tex[m][1] = chem_tex::unit(r[chem::F_wetness]);
		rest_tex[m][2] = chem_tex::fire(r[chem::F_burn], r[chem::F_fire_strength]);
		rest_tex[m][3] = chem_tex::unit(r[chem::F_charge]);
	}
	sim->each_cell(*vol, lo, side, [&](int x, int y, int z, const Voxel &vox, const float *dev) {
		const size_t i = (((size_t)(z - lo[2]) * side) + (y - lo[1])) * side + (x - lo[0]);
		if (!dev) { // at rest: the material's texel, and never burning (burn's rest is 0)
			memcpy(&scratch.tex[i * 4], rest_tex[sim->material_of(vox)], 4);
			return;
		}
		float a[chem::FIELD_COUNT];
		for (int f = 0; f < chem::FIELD_COUNT; f++) a[f] = dev[f] + rest[sim->material_of(vox)][f];
		scratch.tex[i * 4 + 0] = chem_tex::temperature(a[chem::F_temperature]);
		scratch.tex[i * 4 + 1] = chem_tex::unit(a[chem::F_wetness]);
		scratch.tex[i * 4 + 2] = chem_tex::fire(a[chem::F_burn], a[chem::F_fire_strength]);
		scratch.tex[i * 4 + 3] = chem_tex::unit(a[chem::F_charge]);
		if (a[chem::F_burn] > 0) scratch.burning.push_back(Vector3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell));
	});
	scratch.tex_hash = 14695981039346656037ull;
	for (uint8_t b : scratch.tex) scratch.tex_hash = (scratch.tex_hash ^ b) * 1099511628211ull;
}

void ChemState::run() {
	while (true) {
		std::vector<Op> todo;
		std::vector<chem::Zone> zn;
		WorldProps wp;
		bool have_props = false;
		float hz = 10.0f;
		const Volume *v = nullptr;
		uint64_t g = 0;
		{
			std::unique_lock lk(m);
			hz = std::max(0.1f, rate);
			const auto period = std::chrono::duration<double>(1.0 / hz);
			if (cv.wait_for(lk, period, [this] { return quit; })) return;
			todo.swap(ops);
			zn = zones;
			v = vol;
			g = gen;
			if (props_dirty) {
				wp = queued_props;
				props_dirty = false;
				have_props = true;
			}
		}
		if (!sim || !v) continue;
		if (have_props) copy_props(wp);
		for (const Op &o : todo)
			if (o.gen == g) apply(o);
		// The previous swap left the old published buffer here: keep its capacity, drop its contents.
		scratch.changes.clear();
		scratch.burning.clear();
		scratch.bodies.clear();
		scratch.burned_out.clear();
		sim->tick(*v, zn, 1.0f / hz, scratch.changes);
		fill_snapshot(g, zn);
		{
			std::lock_guard lk(m);
			std::swap(published, scratch);
			fresh = true;
		}
	}
}

} // namespace dkv
