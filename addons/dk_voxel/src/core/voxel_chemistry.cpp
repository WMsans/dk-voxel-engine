// The chemistry thread and the snapshot handoff. See voxel_chemistry.h for the shape of the data.
#include "voxel_chemistry.h"

#include "core/chemistry/sim.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace dkv {

namespace {

bool same_pose(const Pose &a, const Pose &b) {
	if (a.t.x != b.t.x || a.t.y != b.t.y || a.t.z != b.t.z) return false;
	for (int i = 0; i < 9; i++)
		if (a.b[i] != b.b[i]) return false;
	return true;
}

} // namespace

const chem::SeedCell *ChemState::Snapshot::Piece::find(uint64_t key) const {
	auto it = std::lower_bound(cells.begin(), cells.end(), key, [](const chem::SeedCell &sc, uint64_t k) {
		return chem::cell_key(sc.x, sc.y, sc.z) < k;
	});
	if (it != cells.end() && chem::cell_key(it->x, it->y, it->z) == key) return &*it;
	return nullptr;
}

ChemState::ChemState() = default;
ChemState::~ChemState() { stop(); }

void ChemState::copy_props(const WorldProps &wp) {
	chem::World w;
	w.ambient = wp.ambient;
	w.charge_speed = wp.charge_speed;
	sim->set_rules(wp.props, w, wp.water_id);
	if (wp.flood) sim->set_flood(wp.flood_up, wp.flood_height);
	else sim->clear_flood();
	sim->set_up(wp.up);
}

void ChemState::start(const Volume &v, uint64_t g) {
	stop();
	sim = std::make_unique<chem::SimSet>(v.cell);
	sim->set_helpers(chem::default_helpers());
	copy_props(props);
	{
		std::lock_guard lk(m);
		vol = &v;
		gen = g;
		cell = v.cell;
		quit = false;
		fresh = false;
		props_dirty = false;
		ops.clear();
		zones.clear();
		frag_poses.clear();
		have_focus = false;
		published = Snapshot();
	}
	next_op_seq = 0;
	applied_op_seq = 0;
	scratch = Snapshot();
	latest = Snapshot(); // the old world's texture and cells are gone
	cube_have = false;
	cube_gen = 0;
	cube_origin = Vector3i();
	cube_side = 0;
	cube_deadline = {};
	pending.clear();
	gathered.clear();
	frag_pending.clear();
	gathered_frags.clear();
	remesh.clear();
	remesh_set.clear();
	apply_t = 0.0f;
	for (int i = 0; i < 3; i++) drain_min[i] = drain_max[i] = drain_cmin[i] = drain_cmax[i] = 0;
	drain_have = false;
	drain_chunk_have = false;
	drain_changed = false;
	for (float &v : drain_removed) v = 0.0f;
	last_stepped = 0;
	tick_ms = 0.0;
	last_dt = 0.0f;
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

void ChemState::set_flood(const Vec3 &up, float height) {
	const bool flood = !std::isnan(height);
	if (props.flood == flood && (!flood || (props.flood_up.x == up.x && props.flood_up.y == up.y && props.flood_up.z == up.z && props.flood_height == height)))
		return;
	props.flood = flood;
	props.flood_up = up;
	props.flood_height = height;
	mark_props();
}

void ChemState::set_up(const Vec3 &up) {
	if (props.up.x == up.x && props.up.y == up.y && props.up.z == up.z) return;
	props.up = up;
	mark_props();
}

void ChemState::set_focus(const Vec3 &pos, bool have) {
	std::lock_guard lk(m);
	focus = pos;
	have_focus = have;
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

void ChemState::put_fragment(int id, std::shared_ptr<FragmentCore> core, const Pose &pose, std::vector<chem::SeedCell> seed) {
	{
		std::lock_guard lk(m);
		Op o;
		o.kind = Op::PUT_FRAGMENT;
		o.gen = gen;
		o.seq = ++next_op_seq;
		o.id = id;
		o.core = std::move(core);
		o.pose = pose;
		o.seed = std::move(seed);
		ops.push_back(o);
		frag_poses[id] = pose;
	}
}

void ChemState::move_fragment(int id, const Pose &pose) {
	std::lock_guard lk(m);
	auto it = frag_poses.find(id);
	if (it != frag_poses.end() && same_pose(it->second, pose)) return; // written only when the pose changed
	frag_poses[id] = pose;
}

void ChemState::move_fragments(const std::vector<std::pair<int, Pose>> &moves) {
	if (moves.empty()) return;
	std::lock_guard lk(m);
	for (const auto &kv : moves) {
		auto it = frag_poses.find(kv.first);
		if (it != frag_poses.end() && same_pose(it->second, kv.second)) continue; // written only when the pose changed
		frag_poses[kv.first] = kv.second;
	}
}

void ChemState::remove_fragment(int id) {
	{
		std::lock_guard lk(m);
		Op o;
		o.kind = Op::REMOVE_FRAGMENT;
		o.gen = gen;
		o.id = id;
		ops.push_back(o);
		frag_poses.erase(id);
	}
}

void ChemState::seed_terrain(std::vector<chem::SeedCell> seed) {
	std::lock_guard lk(m);
	Op o;
	o.kind = Op::SEED_TERRAIN;
	o.gen = gen;
	o.seed = std::move(seed);
	ops.push_back(o);
}

bool ChemState::fragment_pose(int id, Pose &out) const {
	std::lock_guard lk(m);
	auto it = frag_poses.find(id);
	if (it == frag_poses.end()) return false;
	out = it->second;
	return true;
}

bool ChemState::take(uint64_t g) {
	std::lock_guard lk(m);
	if (!fresh) return false;
	fresh = false;
	if (published.gen != g) {
		// A tick from the world reset() dropped: none of it may reach the new volume (Review Focus 2).
		published.swap_state(latest);
		published.swap_cube(latest);
		published.tex_changed = false;
		latest.op_seq = 0;
		latest.changes.clear();
		latest.fragment_changes.clear();
		latest.burning.clear();
		latest.cells.clear();
		latest.pieces.clear();
		latest.tex.clear();
		latest.tex_side = 0;
		latest.tex_hash = 0;
		latest.tex_changed = false;
		return false;
	}
	published.swap_state(latest);
	if (published.tex_changed) {
		published.swap_cube(latest);
		published.tex_changed = false;
	} else {
		latest.tex_changed = false;
	}
	return true;
}

void ChemState::apply(Op &o) {
	switch (o.kind) {
	case Op::ADD_ELEMENT: sim->terrain().add_element(o.element, o.id); break;
	case Op::MOVE_ELEMENT: sim->terrain().move_element(o.id, o.center, o.basis); break;
	case Op::REMOVE_ELEMENT: sim->terrain().remove_element(o.id); break;
	case Op::PUT_FRAGMENT: sim->put(o.id, o.core, o.pose, std::move(o.seed)); break;
	case Op::REMOVE_FRAGMENT: sim->remove(o.id); break;
	case Op::SEED_TERRAIN: sim->terrain().seed(std::move(o.seed)); break;
	}
}

void ChemState::fill_snapshot(uint64_t g, const std::vector<chem::Zone> &zn, const Vec3 &focus, bool have_focus,
		std::chrono::steady_clock::time_point tick_deadline, std::chrono::steady_clock::time_point now, double period_s) {
	scratch.gen = g;
	scratch.op_seq = applied_op_seq;
	scratch.cells.clear();
	scratch.pieces.clear();
	scratch.burning.clear();
	const float cell = this->cell;
	// Sparse active cells: the queries read these, so they are right at any viewer, not only inside the cube.
	sim->terrain().each_stored([&](int x, int y, int z, const float *v) {
		chem::SeedCell sc;
		sc.x = x; sc.y = y; sc.z = z;
		for (int f = 0; f < chem::FIELD_COUNT; f++) sc.v[f] = v[f];
		scratch.cells[chem::cell_key(x, y, z)] = sc;
		if (v[chem::F_burn] > 0) scratch.burning.push_back(Vector3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell));
	});
	for (int id : sim->fragment_ids()) {
		const chem::Sim *fs = sim->fragment(id);
		if (!fs || fs->active_count() == 0) continue;
		Pose p;
		if (!sim->frag_volume_pose(id, p)) continue;
		// Refresh solid/rest totals first so ensure_voxels runs before we read fs->voxel/each_stored.
		int solid = 0;
		double rest_sum[chem::FIELD_COUNT] = {};
		sim->fragment_rest_totals(id, solid, rest_sum);
		if (solid <= 0) continue;
		// A fragment Sim cell's index is its core sample's index; the core sample's local metres are the pose's.
		Snapshot::Piece piece;
		piece.cells.reserve(fs->active_count());
		double dev_sum[3] = {};
		float fire = 0.0f, burn = 0.0f;
		int lit = 0;
		fs->each_stored([&](int x, int y, int z, const float *v) {
			const Voxel vox = fs->voxel(x, y, z);
			if (!fs->holds_state(vox)) return; // pruned by a concurrent/out-of-zone dig
			chem::SeedCell sc;
			sc.x = x; sc.y = y; sc.z = z;
			for (int f = 0; f < chem::FIELD_COUNT; f++) sc.v[f] = v[f];
			piece.cells.push_back(sc);
			const int m = fs->material_of(vox);
			const chem::MaterialProps &mp = fs->props[m];
			auto rest = [&](int field) {
				return chem::FIELDS[field]->rest ? chem::FIELDS[field]->rest(mp, fs->world) : 0.0f;
			};
			dev_sum[0] += v[chem::F_temperature];
			dev_sum[1] += v[chem::F_wetness];
			dev_sum[2] += v[chem::F_charge];
			const float b = v[chem::F_burn] + rest(chem::F_burn);
			if (b > 0.0f) {
				lit++;
				fire += v[chem::F_fire_strength] + rest(chem::F_fire_strength);
				burn = std::max(burn, b);
				// The sample sits on its cell's corner, so the cell's centre is half a cell further; the volume
				// pose already carries the core's origin.
				const Vec3 w = p.to(Vec3((x + 0.5f) * cell, (y + 0.5f) * cell, (z + 0.5f) * cell));
				scratch.burning.push_back(Vector3(w.x, w.y, w.z));
			}
		});
		if (piece.cells.empty()) continue;
		std::sort(piece.cells.begin(), piece.cells.end(), [](const chem::SeedCell &a, const chem::SeedCell &b) {
			return chem::cell_key(a.x, a.y, a.z) < chem::cell_key(b.x, b.y, b.z);
		});
		piece.temperature = (float)((rest_sum[chem::F_temperature] + dev_sum[0]) / solid);
		piece.wetness = (float)((rest_sum[chem::F_wetness] + dev_sum[1]) / solid);
		piece.charge = (float)((rest_sum[chem::F_charge] + dev_sum[2]) / solid);
		piece.burning = lit > 0;
		piece.fire_strength = lit ? fire / lit : 0.0f;
		piece.burn = burn;
		scratch.pieces.emplace(id, std::move(piece));
	}
	if (zn.empty()) { // nobody is watching: no cube, so every query reads rest values
		if (!cube_have || cube_gen != g || cube_side != 0) {
			scratch.tex.clear();
			scratch.tex_origin = Vector3i();
			scratch.tex_side = 0;
			scratch.tex_hash = 0;
			scratch.tex_changed = true;
			cube_have = true;
			cube_gen = g;
			cube_origin = Vector3i();
			cube_side = 0;
		} else {
			scratch.tex_changed = false;
		}
		return;
	}
	// One cube, around the viewer nearest the active camera (else the first viewer). Its side comes from the
	// largest chemistry_distance across the zones, so a second viewer's larger zone is never clipped.
	// ponytail: one cube; one per viewer if split-screen arrives.
	const chem::Zone *zone = &zn.front();
	if (have_focus) {
		float best = (zone->center - focus).len();
		for (const chem::Zone &z : zn) {
			const float d = (z.center - focus).len();
			if (d < best) { best = d; zone = &z; }
		}
	}
	float max_radius = 0.0f;
	for (const chem::Zone &z : zn) max_radius = std::max(max_radius, z.radius);
	const int side = std::min(128, (int)std::ceil(2.0f * max_radius / cell) + 2);
	int lo[3];
	for (int i = 0; i < 3; i++) lo[i] = (int)std::floor(zone->center[i] / cell - side * 0.5f);
	const Vector3i origin(lo[0], lo[1], lo[2]);
	const bool force = !cube_have || cube_gen != g || cube_side != side || cube_origin != origin;
	if (!force && now < cube_deadline) {
		scratch.tex_changed = false;
		return;
	}
	const auto cube_period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(0.5));
	if (force) {
		const auto base = std::chrono::duration<double>(now - tick_deadline).count() < period_s ? tick_deadline : now;
		cube_deadline = base + cube_period;
	} else {
		cube_deadline += cube_period;
		if (cube_deadline <= now) cube_deadline = now + cube_period;
	}
	cube_have = true;
	cube_gen = g;
	cube_origin = origin;
	cube_side = side;

	scratch.tex_origin = origin;
	scratch.tex_side = side;
	scratch.tex_changed = true;
	scratch.tex.resize((size_t)side * side * side * 4);
	const chem::World &w = sim->terrain().world;
	// Rest values depend on the material only, so one table per snapshot does for the whole cube. Most cells
	// have no state at all: their texel is the material's rest texel, a 4-byte copy.
	uint8_t rest_tex[256][4];
	float rest[256][chem::FIELD_COUNT];
	for (int m = 0; m < 256; m++) {
		float *r = rest[m];
		for (int f = 0; f < chem::FIELD_COUNT; f++) r[f] = chem::FIELDS[f]->rest ? chem::FIELDS[f]->rest(sim->terrain().props[m], w) : 0.0f;
		rest_tex[m][0] = chem_tex::temperature(r[chem::F_temperature]);
		rest_tex[m][1] = chem_tex::unit(r[chem::F_wetness]);
		rest_tex[m][2] = chem_tex::fire(r[chem::F_burn], r[chem::F_fire_strength]);
		rest_tex[m][3] = chem_tex::unit(r[chem::F_charge]);
	}
	sim->terrain().each_cell(*vol, lo, side, [&](int x, int y, int z, const Voxel &vox, const float *dev) {
		const size_t i = (((size_t)(z - lo[2]) * side) + (y - lo[1])) * side + (x - lo[0]);
		if (!dev) { // at rest: the material's texel, and never burning (burn's rest is 0)
			memcpy(&scratch.tex[i * 4], rest_tex[sim->terrain().material_of(vox)], 4);
			return;
		}
		float a[chem::FIELD_COUNT];
		for (int f = 0; f < chem::FIELD_COUNT; f++) a[f] = dev[f] + rest[sim->terrain().material_of(vox)][f];
		scratch.tex[i * 4 + 0] = chem_tex::temperature(a[chem::F_temperature]);
		scratch.tex[i * 4 + 1] = chem_tex::unit(a[chem::F_wetness]);
		scratch.tex[i * 4 + 2] = chem_tex::fire(a[chem::F_burn], a[chem::F_fire_strength]);
		scratch.tex[i * 4 + 3] = chem_tex::unit(a[chem::F_charge]);
	});
	scratch.tex_hash = 14695981039346656037ull;
	for (uint8_t b : scratch.tex) scratch.tex_hash = (scratch.tex_hash ^ b) * 1099511628211ull;
}

void ChemState::run() {
	using clock = std::chrono::steady_clock;
	const auto dur = [](double s) {
		return std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(s));
	};
	clock::time_point last_tick = clock::now();
	clock::time_point deadline;
	{
		std::lock_guard lk(m);
		deadline = last_tick + dur(1.0 / std::max(0.1f, rate));
	}
	while (true) {
		std::vector<Op> todo;
		std::vector<chem::Zone> zn;
		std::unordered_map<int, Pose> poses;
		WorldProps wp;
		bool have_props = false;
		Vec3 focus;
		bool have_focus = false;
		float hz = 10.0f;
		const Volume *v = nullptr;
		uint64_t g = 0;
		const clock::time_point tick_deadline = deadline;
		{
			std::unique_lock lk(m);
			if (cv.wait_until(lk, tick_deadline, [this] { return quit; })) return;
			hz = std::max(0.1f, rate);
			todo.swap(ops);
			zn = zones;
			poses = frag_poses;
			focus = this->focus;
			have_focus = this->have_focus;
			v = vol;
			g = gen;
			if (props_dirty) {
				wp = queued_props;
				props_dirty = false;
				have_props = true;
			}
		}
		const double period_s = 1.0 / hz;
		const clock::time_point now = clock::now();
		const float dt = chem::tick_dt(std::chrono::duration<double>(now - last_tick).count(), period_s);
		last_tick = now;
		if (sim && v) {
			if (have_props) copy_props(wp);
			for (Op &o : todo)
				if (o.gen == g) {
					apply(o);
					if (o.seq > applied_op_seq) applied_op_seq = o.seq;
				}
			for (const auto &kv : poses) sim->move(kv.first, kv.second);
			// The previous swap left the old published buffer here: keep its capacity, drop its contents.
			scratch.changes.clear();
			scratch.fragment_changes.clear();
			const auto t0 = clock::now();
			sim->tick(*v, zn, dt, scratch.changes, scratch.fragment_changes);
			const double elapsed_ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count();
			last_stepped = sim->stepped_fragments();
			last_dt = dt;
			tick_ms = elapsed_ms;
			fill_snapshot(g, zn, focus, have_focus, tick_deadline, now, period_s);
			{
				std::lock_guard lk(m);
				// Never drop an untaken cube fill when this tick left the cube unchanged.
				const bool keep_cube = !scratch.tex_changed && published.tex_changed && published.gen == g;
				published.swap_state(scratch);
				if (!keep_cube) published.swap_cube(scratch);
				scratch.tex_changed = false;
				fresh = true;
			}
		}
		deadline += dur(period_s);
		const clock::time_point end = clock::now();
		if (deadline < end) deadline = end;
	}
}

} // namespace dkv