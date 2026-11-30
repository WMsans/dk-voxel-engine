// VoxelWorld: Godot node around dkv::Volume. Worker threads mesh 16^3-cell chunks nearest-first; the main
// thread uploads results to the RenderingServer and (near the viewer) to static trimesh bodies.
#include "voxel_world.h"
#include "noise.h"
#include "voxel_chemistry.h"

#include <godot_cpp/classes/camera3d.hpp>
#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/physics_server3d.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/shader.hpp>
#include <godot_cpp/classes/shader_material.hpp>
#include <godot_cpp/classes/engine.hpp>
#include <godot_cpp/classes/time.hpp>
#include <godot_cpp/classes/viewport.hpp>
#include <godot_cpp/classes/world3d.hpp>
#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/godot.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

using namespace godot;

// Out of line: ChemState is complete only where voxel_chemistry.h is included.
dkv::WorldState::~WorldState() = default;

namespace {

// The field an element writes for a `values` key, -1 when no field is named that.
int field_by_name(const String &name) {
	for (int f = 0; f < dkv::chem::FIELD_COUNT; f++)
		if (name == String(dkv::chem::FIELDS[f]->name)) return f;
	return -1;
}

// The material a fragment is mostly made of, by volume; 0 when it holds nothing.
int dominant_material(const Dictionary &materials) {
	int mat = 0;
	float best = 0.0f;
	for (int i = 0; i < 256; i++) {
		const float v = materials.get(i, 0.0);
		if (v > best) {
			best = v;
			mat = i;
		}
	}
	return mat;
}

bool same_pose(const dkv::Pose &a, const dkv::Pose &b) {
	if (a.t.x != b.t.x || a.t.y != b.t.y || a.t.z != b.t.z) return false;
	for (int i = 0; i < 9; i++)
		if (a.b[i] != b.b[i]) return false;
	return true;
}

// A field's rest value for a material, in the world's ambient.
float rest_value(const dkv::ChemState &chem, int mat, int field) {
	const dkv::chem::MaterialProps &p = chem.props.props[mat];
	const dkv::chem::World w{chem.props.ambient, chem.props.charge_speed, 0};
	return dkv::chem::FIELDS[field]->rest ? dkv::chem::FIELDS[field]->rest(p, w) : 0.0f;
}

// Fills a fragment's aggregate chemical state from its solid samples and the active deviations in `seeds`:
// the mean absolute state of every solid cell, and burning when any of them burns.
void fill_fragment_state(VoxelFragment &f, const std::vector<dkv::chem::SeedCell> &seeds, const dkv::ChemState &chem) {
	const int mat = dominant_material(f.materials);
	const dkv::chem::MaterialProps &mp = chem.props.props[mat];
	const dkv::chem::World world{chem.props.ambient, chem.props.charge_speed, 0};
	if (!f.core) {
		f.temperature = std::isnan(mp.rest_temperature) ? chem.props.ambient : mp.rest_temperature;
		f.wetness = 0.0f;
		f.charge = 0.0f;
		f.burning = false;
		f.fire_strength = 0.0f;
		f.burn = 0.0f;
		return;
	}
	std::vector<dkv::Voxel> vox;
	int size[3] = {0, 0, 0};
	f.core->copy(vox, size);
	const int nx = size[0], ny = size[1], nz = size[2];
	auto rest_of = [&](int m, int field) {
		const dkv::chem::MaterialProps &p = chem.props.props[m];
		return dkv::chem::FIELDS[field]->rest ? dkv::chem::FIELDS[field]->rest(p, world) : 0.0f;
	};
	int solid = 0;
	double sum[3] = {}; // temperature, wetness, charge
	for (const dkv::Voxel &v : vox) {
		if (v.d < 128) continue;
		const int m = dkv::mat_of(v);
		sum[0] += rest_of(m, dkv::chem::F_temperature);
		sum[1] += rest_of(m, dkv::chem::F_wetness);
		sum[2] += rest_of(m, dkv::chem::F_charge);
		solid++;
	}
	float fire = 0.0f, burn = 0.0f;
	int lit = 0;
	for (const dkv::chem::SeedCell &s : seeds) {
		if (s.x < 0 || s.y < 0 || s.z < 0 || s.x >= nx || s.y >= ny || s.z >= nz) continue;
		const dkv::Voxel v = vox[(size_t)s.x + (size_t)nx * ((size_t)s.y + (size_t)ny * (size_t)s.z)];
		if (v.d < 128) continue;
		const int m = dkv::mat_of(v);
		sum[0] += s.v[dkv::chem::F_temperature];
		sum[1] += s.v[dkv::chem::F_wetness];
		sum[2] += s.v[dkv::chem::F_charge];
		const float b = s.v[dkv::chem::F_burn] + rest_of(m, dkv::chem::F_burn);
		if (b > 0.0f) {
			lit++;
			fire += s.v[dkv::chem::F_fire_strength] + rest_of(m, dkv::chem::F_fire_strength);
			burn = std::max(burn, b);
		}
	}
	f.temperature = solid ? (float)(sum[0] / solid) : (std::isnan(mp.rest_temperature) ? chem.props.ambient : mp.rest_temperature);
	f.wetness = solid ? (float)(sum[1] / solid) : 0.0f;
	f.charge = solid ? (float)(sum[2] / solid) : 0.0f;
	f.burning = lit > 0;
	f.fire_strength = lit ? fire / lit : 0.0f;
	f.burn = burn;
}

// An element with no shape yet from a `values` dictionary. An unknown name is reported and skipped; the element
// still exists (it just writes nothing), so a game can add one and move it around.
dkv::chem::Element element_values(const Dictionary &values, float lifetime, float rate) {
	dkv::chem::Element e{};
	for (int i = 0; i < 9; i++) e.basis[i] = i % 4 == 0 ? 1.0f : 0.0f;
	e.mask = 0;
	e.rate = rate;
	e.life = lifetime;
	const Array keys = values.keys();
	for (int i = 0; i < keys.size(); i++) {
		const String key = keys[i];
		const int f = field_by_name(key);
		if (f < 0) {
			UtilityFunctions::push_error("VoxelWorld: add_element: unknown field \"" + key + "\"; ignored");
			continue;
		}
		const Variant v = values[keys[i]];
		if (v.get_type() != Variant::FLOAT && v.get_type() != Variant::INT) {
			UtilityFunctions::push_error("VoxelWorld: add_element: field \"" + key + "\" needs a number; ignored");
			continue;
		}
		e.target[f] = (float)(double)v;
		e.mask |= 1ull << f;
	}
	return e;
}

// A box SDF grid in volume space: `l` maps box-local to volume, `half` is the box's local half extents.
dkv::SdfGrid box_shape_grid(const Transform3D &l, const Vector3 &half, float cell) {
	static const float ID[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
	dkv::SdfGrid g;
	g.cell = cell;
	float mn[3] = {1e20f, 1e20f, 1e20f}, mx[3] = {-1e20f, -1e20f, -1e20f};
	for (int c = 0; c < 8; c++) {
		const Vector3 w = l.xform(Vector3(c & 1 ? half.x : -half.x, c & 2 ? half.y : -half.y, c & 4 ? half.z : -half.z));
		const float v[3] = {(float)w.x, (float)w.y, (float)w.z};
		for (int a = 0; a < 3; a++) mn[a] = std::min(mn[a], v[a]), mx[a] = std::max(mx[a], v[a]);
	}
	int lo[3];
	for (int a = 0; a < 3; a++) {
		lo[a] = (int)std::floor(mn[a] / cell) - 2;
		g.n[a] = (int)std::ceil(mx[a] / cell) + 2 - lo[a] + 1;
		g.origin[a] = lo[a] * cell;
	}
	const Transform3D inv = l.affine_inverse();
	const size_t total = (size_t)g.n[0] * g.n[1] * g.n[2];
	g.sd.resize(total);
	for (int z = 0; z < g.n[2]; z++)
		for (int y = 0; y < g.n[1]; y++)
			for (int x = 0; x < g.n[0]; x++) {
				const Vector3 q = inv.xform(Vector3(g.origin[0] + x * cell, g.origin[1] + y * cell, g.origin[2] + z * cell));
				const float sd = dkv::shape_sdf(dkv::BOX, {(float)q.x, (float)q.y, (float)q.z}, {0, 0, 0},
						{(float)half.x, (float)half.y, (float)half.z}, ID) / cell;
				g.sd[x + g.n[0] * (y + g.n[1] * z)] = (int8_t)std::clamp((int)std::lround(sd * dkv::SdfGrid::SD_SCALE), -127, 127);
			}
	return g;
}

} // namespace

// probe_contact maps volume coordinates (sample * cell); pose() maps the fragment's local frame. local = volume + origin.
static dkv::Pose volume_pose(const dkv::Pose &p, const dkv::Vec3 &o) {
	dkv::Pose q = p;
	q.t = p.t + dkv::Vec3(o.x * p.b[0] + o.y * p.b[1] + o.z * p.b[2],
			o.x * p.b[3] + o.y * p.b[4] + o.z * p.b[5],
			o.x * p.b[6] + o.y * p.b[7] + o.z * p.b[8]);
	return q;
}

void VoxelWorld::ensure_volume() {
	if (st->vol) return;
	ERR_FAIL_COND_MSG(st->cell_size <= 0.0f, "VoxelWorld: cell_size must be > 0");
	ERR_FAIL_COND_MSG(st->bounds_size.x < 0 || st->bounds_size.y < 0 || st->bounds_size.z < 0 || st->bounds_size.x > 128 || st->bounds_size.y > 64 || st->bounds_size.z > 128,
			"VoxelWorld: bounds_size must be 0 (endless) or within 1..128 x 1..64 x 1..128");
	const bool bounded = st->bounds_size.x > 0 && st->bounds_size.y > 0 && st->bounds_size.z > 0;
	ERR_FAIL_COND_MSG(!bounded && st->bounds_size != Vector3i(0, 0, 0), "VoxelWorld: bounds_size components must all be zero or all positive");
	if (bounded)
		st->vol = std::make_unique<dkv::Volume>(st->bounds_size.x, st->bounds_size.y, st->bounds_size.z, st->cell_size);
	else
		st->vol = std::make_unique<dkv::Volume>(st->cell_size);
	st->active_generator = st->generator.is_valid() ? st->generator->create_generator() : nullptr;
	st->generator_class = st->generator.is_valid() ? st->generator->get_class() : String(); // save headers must name this generator
	st->chunks.clear();
	st->chunk_lookup.clear();
	if (bounded) {
		st->chunks.assign((size_t)st->vol->chunk_count(), dkv::WorldState::Chunk());
		for (int z = 0; z < st->ncz(); z++)
			for (int y = 0; y < st->ncy(); y++)
				for (int x = 0; x < st->ncx(); x++) {
					int idx = st->chunk_index(x, y, z);
					dkv::Vec3 o = st->vol->chunk_origin(x, y, z);
					st->chunks[idx].key = dkv::ChunkKey(x, y, z);
					st->chunks[idx].offset = Vector3(o.x, o.y, o.z);
				}
		st->vol->fill_all(st->active_generator.get(), st->thread_count());
		if (!st->save_directory.is_empty()) { // bounded: a file from an earlier run replaces the generated chunk
			std::vector<uint8_t> raw;
			for (dkv::WorldState::Chunk &c : st->chunks)
				if (read_chunk_file(*st, c.key, st->save_directory, st->generator_class, raw)) st->vol->deserialize_chunk(c.key.x, c.key.y, c.key.z, raw.data(), raw.size());
		}
		for (dkv::WorldState::Chunk &c : st->chunks) c.version++;
	}
	dkv::create_far(*st);
	dkv::apply_material_rules(*st);
	st->need_scan = st->need_stream = true;
}

// The chunk list entry for a chunk coordinate, or null when it is not loaded (endless) or out of bounds.
dkv::WorldState::Chunk *VoxelWorld::find_chunk(int cx, int cy, int cz) {
	if (!st->vol) return nullptr;
	if (st->vol->bounded) return st->vol->in_bounds(cx, cy, cz) ? &st->chunks[st->chunk_index(cx, cy, cz)] : nullptr;
	auto it = st->chunk_lookup.find(dkv::ChunkKey(cx, cy, cz));
	return it == st->chunk_lookup.end() ? nullptr : &st->chunks[it->second];
}

// Viewers sharing our World3D drive LOD, collision and streaming. Without one, the active camera does,
// with the world's own collision distance and a view distance that reaches the last LOD band.

void VoxelWorld::apply(dkv::WorldState::Result &r) {
	if (r.job.gen != st->generation) return; // queued before a reset(): never touch the new world
	if (r.job.fragment_id != 0) { apply_fragment(r); return; }
	if (r.job.level > 0) {
		if (is_inside_tree()) dkv::apply_far(*st, *this, gx(), r);
		return;
	}
	if (r.job.is_gen) {
		if (dkv::WorldState::Chunk *c = find_chunk(r.job.key.x, r.job.key.y, r.job.key.z)) {
			c->gen_queued = false;
			dkv::generated_changed(*st, r.job.key, +1); // may complete its own or a neighbour's 3x3x3 block
		}
		// A restored chunk keeps its store entry: it is the authoritative copy until an edit overwrites it.
		if (r.has && r.job.stored.is_empty()) st->store.erase(r.job.key);
		return;
	}
	dkv::WorldState::Chunk *cp = (r.job.index >= 0 && r.job.index < (int)st->chunks.size() && st->chunks[r.job.index].key == r.job.key)
			? &st->chunks[r.job.index]
			: find_chunk(r.job.key.x, r.job.key.y, r.job.key.z);
	if (!cp) return; // unloaded while the job ran
	dkv::WorldState::Chunk &c = *cp;
	if (r.job.version == c.queued_version) c.queued = false;
	if (r.job.version != c.version) st->rescan.push_back(c.key); // edited again meanwhile
	if (r.job.version < c.applied_version || !is_inside_tree()) return;
	st->stat_ms += r.ms;
	st->stat_jobs++;
	c.applied_version = r.job.version;
	if (r.has) {
		upload_chunk(*st, *this, c, r.mesh, st->chunk_transform(gx(), c), r.job.collision && r.job.lod == 0);
	} else {
		free_chunk(*st, c);
		c.collision = r.job.collision;
	}
	c.lod = r.job.lod;
	c.skirts = r.job.skirts;
	dkv::chunk_changed(*st, 0, c.key, &c);
}

void VoxelWorld::queue_fragment_job(const Ref<VoxelFragment> &parent, const Dictionary &result, const std::vector<Ref<VoxelFragment>> &pieces) {
	if (!parent.is_valid() || !parent->core) return;
	dkv::WorldState::Job j;
	j.gen = st->generation;
	j.fragment_id = parent->id;
	j.fragment_version = parent->version;
	j.urgent = true;
	j.prio = -1e6f;
	// One worker mesh per core, so the piece list the worker sees and the one the result is applied to must be
	// the same list: a null-core piece is dropped here and never indexed on the way back.
	std::vector<Ref<VoxelFragment>> live;
	live.reserve(pieces.size());
	for (const Ref<VoxelFragment> &p : pieces)
		if (p.is_valid() && p->core) live.push_back(p);
	j.cores.push_back(parent->core);
	for (const Ref<VoxelFragment> &p : live) j.cores.push_back(p->core);
	{
		std::lock_guard lk(st->qm);
		st->jobs.push(std::move(j));
	}
	st->qcv.notify_all();
	frag_jobs.push_back({st->generation, parent->id, parent->version, parent, live, result});
}

void VoxelWorld::apply_fragment(dkv::WorldState::Result &r) {
	for (size_t i = 0; i < frag_jobs.size(); i++) {
		FragJob &j = frag_jobs[i];
		if (j.gen != r.job.gen || j.id != r.job.fragment_id || j.version != r.job.fragment_version) continue;
		// Copy everything before emitting: a handler may reset() the world and clear frag_jobs.
		const Ref<VoxelFragment> parent = j.parent;
		const std::vector<Ref<VoxelFragment>> pieces = j.pieces;
		const Dictionary result = j.result;
		if (parent.is_valid() && parent->version == j.version && !r.frag_meshes.empty()) {
			parent->set_mesh_data(r.frag_meshes[0]);
			if (!r.frag_boxes.empty()) {
				parent->boxes = r.frag_boxes[0];
				parent->carved = true; // a chemistry batch can open a hole too: collision follows the boxes
			}
		}
		for (size_t k = 0; k < pieces.size(); k++) {
			if (!pieces[k].is_valid()) continue;
			if (k + 1 < r.frag_meshes.size()) pieces[k]->set_mesh_data(r.frag_meshes[k + 1]);
			if (k + 1 < r.frag_boxes.size()) pieces[k]->boxes = r.frag_boxes[k + 1];
		}
		frag_jobs.erase(frag_jobs.begin() + i);
		if (!parent.is_valid()) return;
		emit_signal("fragment_changed", parent, result);
		if (!pieces.empty()) {
			Array arr;
			for (const Ref<VoxelFragment> &p : pieces) arr.push_back(p);
			emit_signal("fragment_split", parent, arr);
		}
		return;
	}
}

void VoxelWorld::apply_fragment_results(uint64_t start_usec, uint64_t budget_usec) {
	if (frag_results.empty()) return;
	std::vector<dkv::WorldState::Result> batch;
	batch.swap(frag_results);
	// Nearest viewer first: the fragment the player is looking at uploads before the far ones.
	const Transform3D gx = this->gx();
	auto dist = [&](const dkv::WorldState::Result &r) {
		Vector3 p;
		bool have = false;
		for (const FragJob &j : frag_jobs)
			if (j.id == r.job.fragment_id && j.parent.is_valid()) {
				Node3D *n = Object::cast_to<Node3D>(ObjectDB::get_instance(j.parent->node));
				if (n) { p = gx.affine_inverse().xform(n->get_global_position()); have = true; }
			}
		if (!have || st->active_viewers.empty()) return 0.0f;
		float best = 1e30f;
		for (const dkv::WorldState::Viewer &v : st->active_viewers) best = std::min(best, p.distance_squared_to(v.pos));
		return best;
	};
	std::sort(batch.begin(), batch.end(), [&](const dkv::WorldState::Result &a, const dkv::WorldState::Result &b) { return dist(a) < dist(b); });
	Time *time = Time::get_singleton();
	size_t i = 0;
	for (; i < batch.size(); i++) {
		if (i > 0 && time->get_ticks_usec() - start_usec >= budget_usec) break; // at least one a frame
		apply(batch[i]); // may reset() the world: apply() drops a result from an older generation
	}
	for (; i < batch.size(); i++) frag_results.push_back(std::move(batch[i]));
}

Dictionary VoxelWorld::do_edit(dkv::Shape s, dkv::Mode m, const Transform3D &xf, Vector3 half, int mat, int power, float strength, bool sharp, const dkv::SdfGrid *grid) {
	ensure_volume();
	Dictionary out, removed;
	float total = 0;
	bool changed = false;
	AABB edited; // the shape's local [-half, half] box, in global space
	if (st->vol) {
		Transform3D l = gx().affine_inverse() * xf;
		Basis b = l.basis.orthonormalized();
		const float B[9] = {(float)b[0][0], (float)b[0][1], (float)b[0][2], (float)b[1][0], (float)b[1][1], (float)b[1][2], (float)b[2][0], (float)b[2][1], (float)b[2][2]};
		dkv::EditResult r = st->vol->edit(s, m, {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z}, {(float)half.x, (float)half.y, (float)half.z}, B, (uint8_t)CLAMP(mat, 0, 255), power, strength, sharp, grid);
		for (int z = r.cmin[2]; z <= r.cmax[2]; z++)
			for (int y = r.cmin[1]; y <= r.cmax[1]; y++)
				for (int x = r.cmin[0]; x <= r.cmax[0]; x++)
					if (dkv::WorldState::Chunk *ch = find_chunk(x, y, z)) ch->version++;
		st->need_scan |= r.changed;
		// Mirror the edit into the far levels fine enough to show it, so a crater is still there from afar.
		// ponytail: far chunks regenerate from the generator when they unload, so a far edit lasts until then.
		std::vector<dkv::WorldState::Job> jobs;
		for (int k = 1; r.changed && k <= (int)st->far.size(); k++) {
			dkv::WorldState::FarLevel &L = st->far[k - 1];
			if (L.vol->cell > MAX(half.x, MAX(half.y, half.z))) break; // smaller than a cell: only dents the coarse surface
			memcpy(L.vol->hardness, st->vol->hardness, sizeof L.vol->hardness);
			memcpy(L.vol->inner, st->vol->inner, sizeof L.vol->inner);
			L.vol->expose_inner = st->vol->expose_inner;
			dkv::EditResult fr = L.vol->edit(s, m, {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z}, {(float)half.x, (float)half.y, (float)half.z}, B, (uint8_t)CLAMP(mat, 0, 255), power, strength, sharp, grid);
			for (int z = fr.cmin[2]; z <= fr.cmax[2]; z++)
				for (int y = fr.cmin[1]; y <= fr.cmax[1]; y++)
					for (int x = fr.cmin[0]; x <= fr.cmax[0]; x++) {
						auto it = L.chunks.find(dkv::ChunkKey(x, y, z));
						if (it == L.chunks.end()) continue;
						it->second.version++;
						dkv::queue_far_mesh(*st, k, it->first, jobs);
					}
		}
		dkv::push_jobs(*st, jobs);
		const float vv = st->vol->cell * st->vol->cell * st->vol->cell;
		for (int i = 0; i < 256; i++)
			if (r.removed[i] > 0) {
				removed[i] = r.removed[i] * vv;
				total += r.removed[i] * vv;
			}
		out["changed"] = r.changed;
		if (r.changed) {
			changed = true;
			Vector3 mn(1e20f, 1e20f, 1e20f), mx(-1e20f, -1e20f, -1e20f);
			for (int i = 0; i < 8; i++) {
				Vector3 p = xf.xform(Vector3(i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z));
				mn = mn.min(p);
				mx = mx.max(p);
			}
			edited = AABB(mn, mx - mn);
		}
	}
	out["removed"] = removed; // material id -> m^3
	out["volume"] = total;
	if (changed) emit_signal("terrain_edited", edited, out);
	return out;
}

void VoxelWorld::_bind_methods() {
	ADD_SIGNAL(MethodInfo("terrain_edited", PropertyInfo(Variant::AABB, "aabb"), PropertyInfo(Variant::DICTIONARY, "result")));
	ADD_SIGNAL(MethodInfo("fragment_burned_out", PropertyInfo(Variant::OBJECT, "fragment", PROPERTY_HINT_RESOURCE_TYPE, "VoxelFragment")));
	ADD_SIGNAL(MethodInfo("fragment_changed", PropertyInfo(Variant::OBJECT, "fragment", PROPERTY_HINT_RESOURCE_TYPE, "VoxelFragment"), PropertyInfo(Variant::DICTIONARY, "result")));
	ADD_SIGNAL(MethodInfo("fragment_split", PropertyInfo(Variant::OBJECT, "fragment", PROPERTY_HINT_RESOURCE_TYPE, "VoxelFragment"), PropertyInfo(Variant::ARRAY, "pieces")));
	ClassDB::bind_method(D_METHOD("reset"), &VoxelWorld::reset);
	ClassDB::bind_method(D_METHOD("save"), &VoxelWorld::save);
	ClassDB::bind_method(D_METHOD("dig_sphere", "center", "radius", "power"), &VoxelWorld::dig_sphere, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("build_sphere", "center", "radius", "material"), &VoxelWorld::build_sphere);
	ClassDB::bind_method(D_METHOD("smooth_sphere", "center", "radius", "strength", "power"), &VoxelWorld::smooth_sphere, DEFVAL(1.0), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("build_box", "transform", "half_extents", "material", "sharp"), &VoxelWorld::build_box, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("dig_box", "transform", "half_extents", "power", "sharp"), &VoxelWorld::dig_box, DEFVAL(0), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("build_cylinder", "transform", "radius", "half_height", "material", "sharp"), &VoxelWorld::build_cylinder, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("dig_cylinder", "transform", "radius", "half_height", "power", "sharp"), &VoxelWorld::dig_cylinder, DEFVAL(0), DEFVAL(true));
	ClassDB::bind_method(D_METHOD("build_mesh", "mesh", "transform", "material"), &VoxelWorld::build_mesh);
	ClassDB::bind_method(D_METHOD("tear_sphere", "center", "radius", "power"), &VoxelWorld::tear_sphere, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("tear_box", "transform", "half_extents", "power"), &VoxelWorld::tear_box, DEFVAL(0));
	ADD_SIGNAL(MethodInfo("exploded", PropertyInfo(Variant::VECTOR3, "center"), PropertyInfo(Variant::FLOAT, "radius"), PropertyInfo(Variant::DICTIONARY, "result")));
	ADD_SIGNAL(MethodInfo("shattered", PropertyInfo(Variant::VECTOR3, "position"), PropertyInfo(Variant::INT, "material"), PropertyInfo(Variant::FLOAT, "volume"), PropertyInfo(Variant::OBJECT, "fragment", PROPERTY_HINT_RESOURCE_TYPE, "VoxelFragment")));
	ClassDB::bind_method(D_METHOD("explode", "center", "radius", "power", "heat"), &VoxelWorld::explode, DEFVAL(1), DEFVAL(800.0));
	ClassDB::bind_method(D_METHOD("impact", "position", "impulse"), &VoxelWorld::impact);
	ClassDB::bind_method(D_METHOD("get_fragments_in", "aabb"), &VoxelWorld::get_fragments_in);
	ClassDB::bind_method(D_METHOD("fragments_touch", "a", "b"), &VoxelWorld::fragments_touch);
	ClassDB::bind_method(D_METHOD("is_fragment_grounded", "fragment"), &VoxelWorld::is_fragment_grounded);
	ClassDB::bind_method(D_METHOD("merge_fragment", "fragment", "transform"), &VoxelWorld::merge_fragment);
	ClassDB::bind_method(D_METHOD("track_fragment", "fragment", "node"), &VoxelWorld::track_fragment);
	ClassDB::bind_method(D_METHOD("untrack_fragment", "fragment"), &VoxelWorld::untrack_fragment);
	ClassDB::bind_method(D_METHOD("release_fragment", "fragment"), &VoxelWorld::release_fragment);
	ClassDB::bind_method(D_METHOD("is_fragment_tracked", "fragment"), &VoxelWorld::is_fragment_tracked);
	ClassDB::bind_method(D_METHOD("get_fragment_material"), &VoxelWorld::get_fragment_material);
	ClassDB::bind_method(D_METHOD("raycast", "origin", "direction", "max_distance", "hit_liquid"), &VoxelWorld::raycast, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("is_in_liquid", "point"), &VoxelWorld::is_in_liquid);
	ClassDB::bind_method(D_METHOD("get_liquid_level", "point"), &VoxelWorld::get_liquid_level);
	ClassDB::bind_method(D_METHOD("get_water_id"), &VoxelWorld::get_water_id);
	ClassDB::bind_method(D_METHOD("is_water_in_view"), &VoxelWorld::is_water_in_view);
	ClassDB::bind_method(D_METHOD("get_density", "position"), &VoxelWorld::get_density);
	ClassDB::bind_method(D_METHOD("add_element_sphere", "center", "radius", "values", "lifetime", "rate"), &VoxelWorld::add_element_sphere, DEFVAL(4.0));
	ClassDB::bind_method(D_METHOD("add_element_box", "transform", "half_extents", "values", "lifetime", "rate"), &VoxelWorld::add_element_box, DEFVAL(4.0));
	ClassDB::bind_method(D_METHOD("move_element", "id", "transform"), &VoxelWorld::move_element);
	ClassDB::bind_method(D_METHOD("remove_element", "id"), &VoxelWorld::remove_element);
	ClassDB::bind_method(D_METHOD("get_chemistry", "position"), &VoxelWorld::get_chemistry);
	ClassDB::bind_method(D_METHOD("get_burning_points", "aabb", "max_points"), &VoxelWorld::get_burning_points, DEFVAL(256));
	ClassDB::bind_method(D_METHOD("get_chemistry_texture"), &VoxelWorld::get_chemistry_texture);
	ClassDB::bind_method(D_METHOD("get_chem_max_batch"), &VoxelWorld::get_chem_max_batch);
	ClassDB::bind_method(D_METHOD("get_chem_max_remesh"), &VoxelWorld::get_chem_max_remesh);
	ClassDB::bind_method(D_METHOD("is_area_ready", "aabb", "need_collision"), &VoxelWorld::is_area_ready, DEFVAL(true));
	ClassDB::bind_method(D_METHOD("set_lod_error", "lod", "error"), &VoxelWorld::set_lod_error);
	ClassDB::bind_method(D_METHOD("get_world_size"), &VoxelWorld::get_world_size);
	ClassDB::bind_method(D_METHOD("get_material_array", "kind"), &VoxelWorld::get_material_array);
	ClassDB::bind_method(D_METHOD("get_pending_count"), &VoxelWorld::get_pending_count);
	ClassDB::bind_method(D_METHOD("get_stats"), &VoxelWorld::get_stats);
	ClassDB::bind_method(D_METHOD("get_visibility_errors"), &VoxelWorld::get_visibility_errors);
#define PROP(type, name) \
	ClassDB::bind_method(D_METHOD("set_" #name, "v"), &VoxelWorld::set_##name); \
	ClassDB::bind_method(D_METHOD("get_" #name), &VoxelWorld::get_##name); \
	ADD_PROPERTY(PropertyInfo(type, #name), "set_" #name, "get_" #name);
	PROP(Variant::FLOAT, cell_size)
	PROP(Variant::VECTOR3I, bounds_size)
	PROP(Variant::INT, threads)
	PROP(Variant::FLOAT, lod1_distance)
	PROP(Variant::FLOAT, lod2_distance)
	PROP(Variant::FLOAT, collision_distance)
	PROP(Variant::INT, collision_layer)
	PROP(Variant::INT, far_levels)
	PROP(Variant::STRING, save_directory)
	PROP(Variant::BOOL, expose_inner_material)
	PROP(Variant::BOOL, chemistry_enabled)
	PROP(Variant::FLOAT, flood_height)
	PROP(Variant::FLOAT, ambient_temperature)
	PROP(Variant::FLOAT, chemistry_rate)
	PROP(Variant::FLOAT, charge_speed)
#undef PROP
	ClassDB::bind_method(D_METHOD("set_material", "material"), &VoxelWorld::set_material);
	ClassDB::bind_method(D_METHOD("get_material"), &VoxelWorld::get_material);
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material", PROPERTY_HINT_RESOURCE_TYPE, "Material"), "set_material", "get_material");
	ClassDB::bind_method(D_METHOD("set_water_material", "material"), &VoxelWorld::set_water_material);
	ClassDB::bind_method(D_METHOD("get_water_material"), &VoxelWorld::get_water_material);
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "water_material", PROPERTY_HINT_RESOURCE_TYPE, "Material"), "set_water_material", "get_water_material");
	ClassDB::bind_method(D_METHOD("set_generator", "generator"), &VoxelWorld::set_generator);
	ClassDB::bind_method(D_METHOD("get_generator"), &VoxelWorld::get_generator);
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "generator", PROPERTY_HINT_RESOURCE_TYPE, "VoxelGenerator"), "set_generator", "get_generator");
	ClassDB::bind_method(D_METHOD("set_material_set", "material_set"), &VoxelWorld::set_material_set);
	ClassDB::bind_method(D_METHOD("get_material_set"), &VoxelWorld::get_material_set);
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "material_set", PROPERTY_HINT_RESOURCE_TYPE, "VoxelMaterialSet"), "set_material_set", "get_material_set");
}

void VoxelWorld::_ready() {
	ensure_volume();
	dkv::start_workers(*st);
	if (st->vol) st->chem->start(*st->vol, st->generation);
}

void VoxelWorld::_notification(int what) {
	if (what == NOTIFICATION_ENTER_TREE) {
		RenderingServer::get_singleton()->connect("frame_pre_draw", callable_mp(this, &VoxelWorld::publish_water_in_view));
	} else if (what == NOTIFICATION_EXIT_TREE) {
		RenderingServer::get_singleton()->disconnect("frame_pre_draw", callable_mp(this, &VoxelWorld::publish_water_in_view));
	}
	if (what == NOTIFICATION_TRANSFORM_CHANGED || what == NOTIFICATION_VISIBILITY_CHANGED) {
		if (!is_inside_tree()) return;
		RenderingServer *rs = RenderingServer::get_singleton();
		auto place = [&](dkv::WorldState::Chunk &c) {
			Transform3D xf = st->chunk_transform(gx(), c);
			if (c.instance.is_valid()) rs->instance_set_transform(c.instance, xf);
			if (c.winstance.is_valid()) rs->instance_set_transform(c.winstance, xf);
			if (c.body.is_valid()) PhysicsServer3D::get_singleton()->body_set_state(c.body, PhysicsServer3D::BODY_STATE_TRANSFORM, xf);
		};
		for (dkv::WorldState::Chunk &c : st->chunks) place(c);
		for (dkv::WorldState::FarLevel &L : st->far)
			for (auto &[key, c] : L.chunks) place(c);
	} else if (what == NOTIFICATION_EXIT_WORLD) { // RIDs belong to the world we are leaving; remesh on re-entry
		for (dkv::WorldState::Chunk &c : st->chunks) {
			free_chunk(*st, c);
			c.applied_version = 0;
		}
		dkv::free_far(*st); // restreamed on re-entry
		dkv::free_mesh_pool(*st); // its instances live in that world's scenario
		st->need_scan = st->need_stream = true;
	} else if (what == NOTIFICATION_PREDELETE) {
		st->chem->stop(); // the thread must be gone before the Volume it reads is dropped
	}
}

VoxelWorld::VoxelWorld() {
	st = std::make_unique<dkv::WorldState>();
	st->chem = std::make_unique<dkv::ChemState>();
	set_notify_transform(true);
}
VoxelWorld::~VoxelWorld() {
	st->chem->stop(); // before the Volume: the thread reads it
	for (FragmentTrack &t : tracks)
		if (t.fragment.is_valid()) { t.fragment->node = ObjectID(); t.fragment->world = nullptr; }
	tracks.clear();
	st->frag_refs.clear();
	st->frag_dirty.clear();
	st->frag_chem_ms.clear();
	dkv::save_world(*st); // flush what this world edited; never deletes files
	dkv::stop_workers(*st);
	for (dkv::WorldState::Chunk &c : st->chunks) free_chunk(*st, c);
	dkv::free_far(*st);
	dkv::free_mesh_pool(*st);
}

Error VoxelWorld::save() { return dkv::save_world(*st); }

void VoxelWorld::reset() {
	st->chem->stop(); // joins the chemistry thread before the Volume goes (Review Focus 2)
	for (FragmentTrack &t : tracks)
		if (t.fragment.is_valid()) { t.fragment->node = ObjectID(); t.fragment->world = nullptr; }
	tracks.clear(); // the fresh Sim has none of these bodies
	st->frag_refs.clear();
	st->frag_dirty.clear();
	st->frag_chem_ms.clear();
	frag_jobs.clear();
	frag_results.clear();
	st->generation++; // results still in flight belong to the world we are dropping
	dkv::stop_workers(*st);
	if (dkv::save_world(*st) == OK) {
		st->store.clear(); // everything reached disk (or save_directory is empty, so there is nothing to keep)
	} else { // do not discard edits a later save() could still write
		UtilityFunctions::push_error("VoxelWorld: reset could not write every edited chunk; keeping them for a later save()");
		for (const dkv::ChunkKey &key : st->vol->loaded_chunks())
			if (st->vol->is_modified(key.x, key.y, key.z)) store_chunk(*st, key, false); // the flush just failed: keep in memory
	}
	for (dkv::WorldState::Chunk &c : st->chunks) free_chunk(*st, c);
	dkv::free_far(*st);
	dkv::free_mesh_pool(*st);
	st->far.clear();
	st->chunks.clear();
	st->chunk_lookup.clear();
	st->coll_queue.clear();
	st->vol.reset();
	st->active_viewers.clear();
	st->streamed_viewers.clear();
	ensure_volume();
	dkv::start_workers(*st);
	if (st->vol) st->chem->start(*st->vol, st->generation);
	blasts.clear();
	// A reset drops the old generation's snapshot: the old cube must not keep shading the new world.
	st->chem_texture.unref();
	st->chem_origin = Vector3();
	st->chem_size = 0.0f;
	st->chem_tex_uploaded = false;
	dkv::push_chemistry_params(*st);
}

void VoxelWorld::_process(double delta) {
	if (!st->vol || st->workers.empty()) return;
	dkv::update_viewers(*st, *this);
	chem_process(delta);
	dkv::scan(*st, 1000); // targeted rescans in full, then 1 ms of the pass over every chunk
	if (st->need_far) st->need_far = dkv::stream_far(*st);
	std::vector<dkv::WorldState::Result> rs;
	{
		std::lock_guard lk(st->qm);
		rs.swap(st->results);
	}
	for (dkv::WorldState::Result &r : rs) {
		if (r.job.fragment_id != 0) frag_results.push_back(std::move(r)); // uploaded within 2 ms, nearest first
		else if (r.job.urgent) apply(r); // edits show up the frame they finish
		else st->pending.push_back(std::move(r));
	}
	// Main-thread budget after the edits' meshes: 2 ms of fragment uploads, nearest first, at least one.
	const uint64_t t0 = Time::get_singleton()->get_ticks_usec();
	apply_fragment_results(t0, 2000);
	if (is_inside_tree()) dkv::build_collisions(*st, *this, t0, 2000);
	while (!st->pending.empty() && Time::get_singleton()->get_ticks_usec() - t0 < 4000) { // streaming: 4 ms a frame
		apply(st->pending.front());
		st->pending.pop_front();
	}
	if (st->shown != is_visible_in_tree()) {
		st->shown = !st->shown;
		dkv::refresh_visibility(*st);
	}
	push_water_camera();
}

void VoxelWorld::push_water_camera() {
	dkv::WorldState::WaterCamera now;
	if (const Camera3D *cam = is_inside_tree() ? get_viewport()->get_camera_3d() : nullptr) now.in = is_in_liquid(cam->get_global_position());
	if (st->water_material.is_valid()) now.water_material = st->water_material->get_rid();
	if (now == st->water_camera_pushed) return;
	st->water_camera_pushed = now;
	if (now.water_material.is_valid()) RenderingServer::get_singleton()->material_set_param(now.water_material, "water_camera_in", now.in);
}

bool VoxelWorld::is_water_in_view() {
	const Camera3D *cam = !st->water_chunks.empty() && is_inside_tree() && is_visible_in_tree() ? get_viewport()->get_camera_3d() : nullptr;
	if (!cam) return false;
	const TypedArray<Plane> fr = cam->get_frustum(); // world space, normals out
	Plane planes[6];
	const int np = std::min((int)fr.size(), 6);
	for (int i = 0; i < np; i++) planes[i] = fr[i];
	const Transform3D g = gx();
	auto seen = [&](const dkv::WorldState::Chunk &c) {
		if (!c.winstance.is_valid() || !c.visible) return false;
		const AABB b = st->chunk_transform(g, c).xform(c.waabb);
		for (int i = 0; i < np; i++) { // outside a plane if even its corner deepest behind it is in front
			const Vector3 &n = planes[i].normal;
			const Vector3 p(n.x > 0 ? b.position.x : b.position.x + b.size.x, n.y > 0 ? b.position.y : b.position.y + b.size.y,
					n.z > 0 ? b.position.z : b.position.z + b.size.z);
			if (planes[i].distance_to(p) > 0.0f) return false;
		}
		return true;
	};
	for (const auto &[k, key] : st->water_chunks) { // the chunks with a water instance, near (level 0) and far
		const dkv::WorldState::Chunk *c = nullptr;
		if (k == 0) c = find_chunk(key.x, key.y, key.z);
		else if (k <= (int)st->far.size()) {
			auto it = st->far[k - 1].chunks.find(key);
			if (it != st->far[k - 1].chunks.end()) c = &it->second;
		}
		if (c && seen(*c)) return true;
	}
	return false;
}

// ponytail: one flag on the material, so two worlds sharing a water material (or a second viewport) can switch the
// copy off for each other; publish per viewport if that ever happens.
void VoxelWorld::publish_water_in_view() {
	if (st->water_material.is_null() || Engine::get_singleton()->is_editor_hint()) return; // never write meta into the saved .tres
	const bool in_view = is_water_in_view();
	if (!st->water_material->has_meta("water_in_view") || bool(st->water_material->get_meta("water_in_view")) != in_view)
		st->water_material->set_meta("water_in_view", in_view);
}

Dictionary VoxelWorld::dig_sphere(Vector3 c, float r, int power) { return do_edit(dkv::SPHERE, dkv::ERASE, Transform3D(Basis(), c), Vector3(r, r, r), 0, power, 1, false); }
Dictionary VoxelWorld::build_sphere(Vector3 c, float r, int mat) { return do_edit(dkv::SPHERE, dkv::BUILD, Transform3D(Basis(), c), Vector3(r, r, r), mat, 0, 1, false); }
Dictionary VoxelWorld::smooth_sphere(Vector3 c, float r, float strength, int power) { return do_edit(dkv::SPHERE, dkv::SMOOTH, Transform3D(Basis(), c), Vector3(r, r, r), 0, power, strength, false); }
Dictionary VoxelWorld::build_box(const Transform3D &xf, Vector3 half, int mat, bool sharp) { return do_edit(dkv::BOX, dkv::BUILD, xf, half, mat, 0, 1, sharp); }
Dictionary VoxelWorld::dig_box(const Transform3D &xf, Vector3 half, int power, bool sharp) { return do_edit(dkv::BOX, dkv::ERASE, xf, half, 0, power, 1, sharp); }
Dictionary VoxelWorld::build_cylinder(const Transform3D &xf, float r, float hh, int mat, bool sharp) { return do_edit(dkv::CYLINDER, dkv::BUILD, xf, Vector3(r, hh, r), mat, 0, 1, sharp); }
Dictionary VoxelWorld::dig_cylinder(const Transform3D &xf, float r, float hh, int power, bool sharp) { return do_edit(dkv::CYLINDER, dkv::ERASE, xf, Vector3(r, hh, r), 0, power, 1, sharp); }

Dictionary VoxelWorld::build_mesh(const Ref<Mesh> &mesh, const Transform3D &xf, int mat) {
	ensure_volume();
	ERR_FAIL_COND_V(mesh.is_null() || !st->vol, Dictionary());
	const Transform3D l = gx().affine_inverse() * xf; // into volume space, where the grid lines up with the voxels
	const PackedVector3Array faces = mesh->get_faces();
	std::vector<dkv::Vec3> tris;
	tris.reserve(faces.size());
	for (const Vector3 &p : faces) {
		const Vector3 q = l.xform(p);
		tris.push_back({(float)q.x, (float)q.y, (float)q.z});
	}
	const dkv::SdfGrid g = dkv::voxelize_triangles(tris, st->vol->cell);
	if (g.sd.empty()) return Dictionary();
	return do_grid(g, dkv::BUILD, mat, 0);
}

Dictionary VoxelWorld::do_grid(const dkv::SdfGrid &g, dkv::Mode m, int mat, int power) {
	const Vector3 half = Vector3(g.n[0] - 1, g.n[1] - 1, g.n[2] - 1) * (g.cell * 0.5f);
	const Vector3 center = Vector3(g.origin[0], g.origin[1], g.origin[2]) + half;
	return do_edit(dkv::MESH, m, gx() * Transform3D(Basis(), center), half, mat, power, 1, false, &g);
}

Ref<VoxelFragment> VoxelWorld::tear_sphere(Vector3 c, float radius, int power) {
	ensure_volume();
	ERR_FAIL_COND_V(!st->vol, Ref<VoxelFragment>());
	ERR_FAIL_COND_V_MSG(radius <= 0.0f || radius > 8.0f, Ref<VoxelFragment>(), "VoxelWorld: tear_sphere radius must be within (0, 8]");
	const Vector3 l = gx().affine_inverse().xform(c);
	const float cell = st->vol->cell;
	const uint32_t seed = dkv::hash3((int)std::floor(l.x / cell), (int)std::floor(l.y / cell), (int)std::floor(l.z / cell), 0x7ea2u); // a different lump per spot
	const dkv::SdfGrid shape = dkv::lumpy_ball({(float)l.x, (float)l.y, (float)l.z}, radius, cell, seed);
	Ref<VoxelFragment> f;
	f.instantiate();
	f->grid = st->vol->capture(shape, power);
	f->volume = dkv::grid_solid(f->grid, f->pivot);
	if (f->volume < 8.0f * cell * cell * cell) return Ref<VoxelFragment>(); // a sliver: nothing to hold
	f->core = dkv::FragmentCore::make(f->grid, f->pivot, *st->vol);
	f->id = next_fragment_id++;
	const dkv::MeshData m = f->core->mesh();
	if (m.idx.empty()) return Ref<VoxelFragment>();
	f->refresh_state(st->physical);
	f->set_mesh_data(m);
	f->center = gx().xform(Vector3(f->pivot.x, f->pivot.y, f->pivot.z));

	dkv::Pose tp;
	tp.t = f->pivot;
	std::vector<dkv::chem::SeedCell> seeds = tear_seeds(*f.ptr());
	f->chem_seed = seeds;
	fill_fragment_state(*f.ptr(), seeds, *st->chem);
	st->chem->put_fragment((int)f->id, f->core, tp, std::move(seeds));
	f->chem_put_seq = st->chem->queued_op_seq();
	st->frag_refs[f->id] = f;

	do_grid(shape, dkv::ERASE, 0, power);
	return f;
}

Ref<VoxelFragment> VoxelWorld::tear_box(const Transform3D &xf, Vector3 half, int power) {
	ensure_volume();
	ERR_FAIL_COND_V(!st->vol, Ref<VoxelFragment>());
	ERR_FAIL_COND_V_MSG(half.x <= 0.0f || half.y <= 0.0f || half.z <= 0.0f || half.x > 8.0f || half.y > 8.0f || half.z > 8.0f,
			Ref<VoxelFragment>(), "VoxelWorld: tear_box half extents must be within (0, 8]");
	const Transform3D l = gx().affine_inverse() * xf;
	const Basis b = l.basis.orthonormalized();
	const Transform3D lb(b, l.origin);
	const float cell = st->vol->cell;
	const dkv::SdfGrid shape = box_shape_grid(lb, half, cell);
	Ref<VoxelFragment> f;
	f.instantiate();
	f->grid = st->vol->capture(shape, power);
	f->volume = dkv::grid_solid(f->grid, f->pivot);
	if (f->volume < 8.0f * cell * cell * cell) return Ref<VoxelFragment>(); // a sliver: nothing to hold
	f->core = dkv::FragmentCore::make(f->grid, f->pivot, *st->vol);
	f->id = next_fragment_id++;
	const dkv::MeshData m = f->core->mesh();
	if (m.idx.empty()) return Ref<VoxelFragment>();
	f->refresh_state(st->physical);
	f->set_mesh_data(m);
	f->center = gx().xform(Vector3(f->pivot.x, f->pivot.y, f->pivot.z));

	dkv::Pose tp;
	tp.t = f->pivot;
	std::vector<dkv::chem::SeedCell> seeds = tear_seeds(*f.ptr());
	f->chem_seed = seeds;
	fill_fragment_state(*f.ptr(), seeds, *st->chem);
	st->chem->put_fragment((int)f->id, f->core, tp, std::move(seeds));
	f->chem_put_seq = st->chem->queued_op_seq();
	st->frag_refs[f->id] = f;

	do_grid(shape, dkv::ERASE, 0, power);
	return f;
}

Dictionary VoxelWorld::explode(Vector3 center, float radius, int power, float heat) {
	ERR_FAIL_COND_V_MSG(!(radius > 0.0f), Dictionary(), "VoxelWorld: explode radius must be > 0");
	Dictionary out = dig_sphere(center, radius, power);
	Dictionary removed = out["removed"];
	float total = out["volume"];
	const Vector3 half(radius, radius, radius);
	const TypedArray<VoxelFragment> hit = get_fragments_in(AABB(center - half, half * 2.0f));
	for (int i = 0; i < hit.size(); i++) {
		const Ref<VoxelFragment> f = hit[i];
		const Dictionary r = f->dig_sphere(center, radius, power);
		if (!bool(r["changed"])) continue;
		out["changed"] = true;
		total += (float)r["volume"];
		const Dictionary rm = r["removed"];
		const Array keys = rm.keys();
		for (int k = 0; k < keys.size(); k++) removed[keys[k]] = (float)removed.get(keys[k], 0.0) + (float)rm[keys[k]];
	}
	out["removed"] = removed;
	out["volume"] = total;
	if (heat > 0.0f) {
		Dictionary values;
		values["temperature"] = heat;
		values["fire_strength"] = 1.0;
		add_element_sphere(center, radius * 1.5f, values, 0.5f, 10.0f); // past the hole: what is left is the rim
	}
	emit_signal("exploded", center, radius, out);
	return out;
}

Dictionary VoxelWorld::impact(Vector3 position, float impulse) {
	ensure_volume();
	Dictionary out;
	out["changed"] = false;
	out["removed"] = Dictionary();
	out["volume"] = 0.0;
	if (!st->vol) return out;
	bool want[256], any = false;
	for (int i = 0; i < 256; i++) {
		want[i] = st->physical[i].shatter_impulse > 0.0f && impulse >= st->physical[i].shatter_impulse;
		any = any || want[i];
	}
	const Vector3 l = gx().affine_inverse().xform(position);
	int c[3];
	if (!any || !dkv::nearest_cell(*st->vol, {(float)l.x, (float)l.y, (float)l.z}, want, c)) return out;
	const uint8_t m = dkv::mat_of(st->vol->get(c[0], c[1], c[2]));
	const auto cells = dkv::connected_cells(*st->vol, c[0], c[1], c[2], st->physical[m].shatter_radius / st->vol->cell);
	// A grid that erases exactly these samples, so the edit path (chunks, far levels, saving, the signal) is the usual one.
	dkv::SdfGrid g;
	g.cell = st->vol->cell;
	int lo[3] = {INT32_MAX, INT32_MAX, INT32_MAX}, hi[3] = {INT32_MIN, INT32_MIN, INT32_MIN};
	for (const auto &q : cells)
		for (int a = 0; a < 3; a++) {
			lo[a] = MIN(lo[a], q[a]);
			hi[a] = MAX(hi[a], q[a]);
		}
	for (int a = 0; a < 3; a++) {
		g.n[a] = hi[a] - lo[a] + 3;
		g.origin[a] = (lo[a] - 1) * g.cell;
	}
	g.sd.assign((size_t)g.n[0] * g.n[1] * g.n[2], 127);
	for (const auto &q : cells) g.sd[(q[0] - lo[0] + 1) + g.n[0] * ((q[1] - lo[1] + 1) + g.n[1] * (q[2] - lo[2] + 1))] = -16;
	const bool inner = st->vol->expose_inner;
	st->vol->expose_inner = false; // what it was set in did not break
	out = do_grid(g, dkv::ERASE, 0, 255);
	st->vol->expose_inner = inner;
	if (bool(out["changed"])) emit_signal("shattered", position, (int)m, out["volume"], Variant());
	return out;
}

TypedArray<VoxelFragment> VoxelWorld::get_fragments_in(const AABB &aabb) {
	TypedArray<VoxelFragment> out;
	for (const FragmentTrack &t : tracks) {
		if (!t.fragment.is_valid() || !t.fragment->mesh.is_valid()) continue;
		Node3D *n = Object::cast_to<Node3D>(ObjectDB::get_instance(t.node));
		if (!n) continue;
		if (n->get_global_transform().xform(t.fragment->mesh->get_aabb()).intersects(aabb)) out.push_back(t.fragment);
	}
	return out;
}

bool VoxelWorld::fragments_touch(const Ref<VoxelFragment> &a, const Ref<VoxelFragment> &b) {
	if (a.is_null() || b.is_null() || !a->core || !b->core) return false;
	if (!a->node3d() || !b->node3d()) return false;
	return dkv::FragmentCore::touch(*a->core, volume_pose(a->pose(), a->core->origin), *b->core, volume_pose(b->pose(), b->core->origin));
}

bool VoxelWorld::is_fragment_grounded(const Ref<VoxelFragment> &f) {
	if (f.is_null() || !f->core || !f->node3d() || !st->vol) return false;
	return dkv::FragmentCore::touch_volume(*f->core, volume_pose(f->pose(), f->core->origin), *st->vol);
}

Ref<Material> VoxelWorld::get_fragment_material() {
	if (st->fragment_material.is_null()) {
		ShaderMaterial *sm = Object::cast_to<ShaderMaterial>(st->material.ptr());
		if (!sm) return st->material;
		st->fragment_material = sm->duplicate(); // has no textures yet: the world pushes those past the resource
		// The variant reads its per-vertex chemistry from CUSTOM0, which only a fragment's mesh carries; the chunk
		// shader keeps sampling the cube. One #define keeps both looks in one file.
		Ref<Shader> base = sm->get_shader();
		if (base.is_valid()) {
			Ref<Shader> variant = base->duplicate();
			variant->set_code("#define VOXEL_FRAGMENT\n" + base->get_code());
			st->fragment_material->set_shader(variant);
		}
		st->fragment_material->set_shader_parameter("object_space", true);
		dkv::apply_material_set(*st);
	}
	return st->fragment_material;
}

Dictionary VoxelWorld::merge_fragment(const Ref<VoxelFragment> &f, const Transform3D &xf) {
	ensure_volume();
	ERR_FAIL_COND_V(f.is_null() || !st->vol, Dictionary());
	ERR_FAIL_COND_V_MSG(!Math::is_equal_approx(f->grid.cell, st->vol->cell), Dictionary(), "VoxelWorld: fragment came from a world with another cell_size");
	const Transform3D l = gx().affine_inverse() * xf;
	const Basis b = l.basis.orthonormalized();
	const float B[9] = {(float)b[0][0], (float)b[0][1], (float)b[0][2], (float)b[1][0], (float)b[1][1], (float)b[1][2], (float)b[2][0], (float)b[2][1], (float)b[2][2]};
	// The live core is in the fragment's local frame (local 0 = the tear pivot), so the source pivot is 0.
	const dkv::SdfGrid g = f->core ? dkv::moved_grid(f->core->grid(), {0, 0, 0}, B, {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z})
								 : dkv::moved_grid(f->grid, f->pivot, B, {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z});
	const Dictionary out = do_grid(g, dkv::BUILD, 0, 0);
	// The piece's state goes into the cells it builds, one seed per active cell, so a burning half keeps
	// burning and the other half stays at rest.
	if (f->core && !g.sd.empty()) {
		std::vector<dkv::chem::SeedCell> seeds;
		const float cell = st->vol->cell;
		auto it = st->chem->latest.pieces.find((int)f->id);
		if (it != st->chem->latest.pieces.end() && !it->second.cells.empty()) {
			for (const dkv::chem::SeedCell &sc : it->second.cells) {
				const dkv::Vec3 lp = f->core->sample_pos(sc.x, sc.y, sc.z);
				const Vector3 w = l.xform(Vector3(lp.x, lp.y, lp.z));
				dkv::chem::SeedCell t;
				t.x = (int)std::floor(w.x / cell);
				t.y = (int)std::floor(w.y / cell);
				t.z = (int)std::floor(w.z / cell);
				for (int field = 0; field < dkv::chem::FIELD_COUNT; field++) t.v[field] = sc.v[field];
				seeds.push_back(t);
			}
		} else if (f->chem_put_seq != 0 && st->chem->latest.op_seq < f->chem_put_seq) {
			// Not stepped yet: the cells it was born with are its state.
			for (const dkv::chem::SeedCell &sc : f->chem_seed) {
				const dkv::Vec3 lp = f->core->sample_pos(sc.x, sc.y, sc.z);
				const Vector3 w = l.xform(Vector3(lp.x, lp.y, lp.z));
				dkv::chem::SeedCell t;
				t.x = (int)std::floor(w.x / cell);
				t.y = (int)std::floor(w.y / cell);
				t.z = (int)std::floor(w.z / cell);
				for (int field = 0; field < dkv::chem::FIELD_COUNT; field++) t.v[field] = sc.v[field];
				seeds.push_back(t);
			}
		}
		st->chem->seed_terrain(std::move(seeds));
	}
	untrack_fragment(f); // merged: the body is done, so stop following it
	if (f->core) {
		st->chem->remove_fragment((int)f->id);
		st->frag_refs.erase(f->id);
		st->frag_dirty.erase(f->id);
		st->frag_chem_ms.erase(f->id);
	}
	return out;
}

std::vector<dkv::chem::SeedCell> VoxelWorld::tear_seeds(const VoxelFragment &f) const {
	std::vector<dkv::chem::SeedCell> out;
	if (!f.core || !st->vol) return out;
	const auto &cells = st->chem->latest.cells;
	if (cells.empty()) return out;
	const float cell = st->vol->cell;
	const dkv::FragmentCore::Bounds b = f.core->bounds();
	for (int z = 0; z <= b.hi[2]; z++)
		for (int y = 0; y <= b.hi[1]; y++)
			for (int x = 0; x <= b.hi[0]; x++) {
				if (f.core->vol.get(x, y, z).d < 128) continue;
				const dkv::Vec3 lp = f.core->sample_pos(x, y, z);
				const dkv::Vec3 vp(lp.x + f.pivot.x, lp.y + f.pivot.y, lp.z + f.pivot.z);
				auto it = cells.find(dkv::chem::cell_key((int)std::floor(vp.x / cell), (int)std::floor(vp.y / cell), (int)std::floor(vp.z / cell)));
				if (it == cells.end()) continue;
				dkv::chem::SeedCell sc = it->second;
				sc.x = x; sc.y = y; sc.z = z;
				out.push_back(sc);
			}
	// A torn piece is on fire as a whole: seed every solid cell with the mean of the lit ones, so the fire
	// cannot strand a part of the piece behind the gap it burned.
	float burn = 0.0f, fire = 0.0f, temp = 0.0f;
	int lit = 0;
	for (const dkv::chem::SeedCell &sc : out)
		if (sc.v[dkv::chem::F_burn] > 0) {
			lit++;
			burn += sc.v[dkv::chem::F_burn];
			fire += sc.v[dkv::chem::F_fire_strength];
			temp += sc.v[dkv::chem::F_temperature];
		}
	if (lit) {
		burn /= lit; fire /= lit; temp /= lit;
		auto seeded = [&](int x, int y, int z) {
			for (const dkv::chem::SeedCell &sc : out)
				if (sc.x == x && sc.y == y && sc.z == z) return true;
			return false;
		};
		for (int z = 0; z <= b.hi[2]; z++)
			for (int y = 0; y <= b.hi[1]; y++)
				for (int x = 0; x <= b.hi[0]; x++) {
					if (f.core->vol.get(x, y, z).d < 128 || seeded(x, y, z)) continue;
					dkv::chem::SeedCell sc;
					sc.x = x; sc.y = y; sc.z = z;
					for (int field = 0; field < dkv::chem::FIELD_COUNT; field++) sc.v[field] = 0;
					sc.v[dkv::chem::F_burn] = burn;
					sc.v[dkv::chem::F_fire_strength] = fire;
					sc.v[dkv::chem::F_temperature] = temp;
					out.push_back(sc);
				}
	}
	return out;
}

bool VoxelWorld::fragment_pose(uint64_t id, dkv::Pose &out) const { return st->chem->fragment_pose((int)id, out); }

void VoxelWorld::track_fragment(const Ref<VoxelFragment> &f, Node3D *node) {
	ERR_FAIL_COND_MSG(f.is_null() || node == nullptr, "VoxelWorld: track_fragment needs a fragment and a node");
	ensure_volume();
	ERR_FAIL_COND(!st->vol);
	untrack_fragment(f); // one body per fragment
	f->node = ObjectID(node->get_instance_id());
	f->world = this;
	const dkv::Pose p = f->pose();
	bool start_live = false;
	if (f->core && st->frag_refs.find(f->id) == st->frag_refs.end()) {
		std::vector<dkv::chem::SeedCell> seeds = tear_seeds(*f.ptr());
		f->chem_seed = seeds;
		st->chem->put_fragment((int)f->id, f->core, p, std::move(seeds));
		f->chem_put_seq = st->chem->queued_op_seq();
		st->frag_refs[f->id] = f;
	} else if (f->core) {
		st->chem->move_fragment((int)f->id, p); // a piece or a re-tracked fragment resumes where it was
		start_live = f->chem_put_seq == 0;
	}
	tracks.push_back({ObjectID(node->get_instance_id()), f, 0, p, true, start_live});
}

void VoxelWorld::untrack_fragment(const Ref<VoxelFragment> &f) {
	for (size_t i = 0; i < tracks.size(); i++)
		if (tracks[i].fragment == f) {
			if (f.is_valid()) {
				f->node = ObjectID();
				f->world = nullptr;
			}
			tracks[i] = tracks.back();
			tracks.pop_back();
			return;
		}
}

void VoxelWorld::release_fragment(const Ref<VoxelFragment> &f) {
	if (f.is_null()) return;
	untrack_fragment(f);
	st->chem->remove_fragment((int)f->id);
	st->frag_refs.erase(f->id);
	st->frag_dirty.erase(f->id);
	st->frag_chem_ms.erase(f->id);
}

bool VoxelWorld::is_fragment_tracked(const Ref<VoxelFragment> &f) const {
	for (const FragmentTrack &t : tracks)
		if (t.fragment == f) return true;
	return false;
}

// Chemistry updates a fragment's mesh and its per-vertex look at most every 0.5 s; a queued change is never
// dropped, only applied later.
static constexpr uint64_t CHEM_REMESH_MS = 500;
// Per-frame budget for 2 Hz vertex chemistry updates, oldest first (at least one a frame).
static constexpr uint64_t CHEM_VERTEX_BUDGET_USEC = 500;

void VoxelWorld::process_fragments(bool took) {
	const dkv::ChemState::Snapshot &snap = st->chem->latest;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	std::vector<std::pair<int, dkv::Pose>> moved;
	struct VertexDue {
		VoxelFragment *f;
		uint64_t look_ms;
		uint64_t id;
		bool live;
	};
	std::vector<VertexDue> vertex_due;
	for (size_t i = 0; i < tracks.size();) {
		FragmentTrack &t = tracks[i];
		Node3D *node = Object::cast_to<Node3D>(ObjectDB::get_instance(t.node));
		VoxelFragment *f = t.fragment.ptr();
		if (!node || !f) { // Review Focus 3: a freed body is dropped quietly, no error and no signal
			if (f) {
				if (f->core) {
					st->chem->remove_fragment((int)f->id);
					st->frag_refs.erase(f->id);
					st->frag_dirty.erase(f->id);
					st->frag_chem_ms.erase(f->id);
				}
				f->node = ObjectID();
				f->world = nullptr;
			}
			tracks[i] = tracks.back();
			tracks.pop_back();
			continue;
		}
		const dkv::Pose p = f->pose();
		if (!t.pose_valid || !same_pose(t.last_pose, p)) {
			moved.emplace_back((int)f->id, p);
			t.last_pose = p;
			t.pose_valid = true;
		}
		if (took) {
			auto it = snap.pieces.find((int)f->id);
			const bool live = it != snap.pieces.end() && !it->second.cells.empty();
			// A piece at rest holds no cell state (the sim frees it), so its summary is only updated on snapshots
			// where it is active, plus once when it goes quiet to return to rest values.
			if (live) {
				const dkv::ChemState::Snapshot::Piece &pc = it->second;
				f->temperature = pc.temperature;
				f->wetness = pc.wetness;
				f->charge = pc.charge;
				f->fire_strength = pc.fire_strength;
				f->burn = pc.burn;
				f->burning = pc.burning;
				t.chem_live = true;
				f->chem_put_seq = 0;
				f->chem_seed.clear();
			} else if (f->chem_put_seq == 0 ? t.chem_live : snap.op_seq >= f->chem_put_seq) {
				fill_fragment_state(*f, {}, *st->chem); // one rest fill: its last cell state is gone
				t.chem_live = false;
				f->chem_put_seq = 0;
				f->chem_seed.clear();
			}
		}
		// The look: a fragment whose cells hold state rewrites its CUSTOM0 bytes at 2 Hz, and one that just went
		// quiet gets one last write so its last heat does not stay pinned on the mesh.
		if ((t.chem_live || f->look_live) && now - f->look_ms >= CHEM_REMESH_MS) {
			vertex_due.push_back({f, f->look_ms, f->id, t.chem_live});
		}
		++i;
	}
	if (!moved.empty()) st->chem->move_fragments(moved);
	if (!vertex_due.empty()) {
		std::sort(vertex_due.begin(), vertex_due.end(), [](const VertexDue &a, const VertexDue &b) {
			return a.look_ms < b.look_ms || (a.look_ms == b.look_ms && a.id < b.id);
		});
		Time *time = Time::get_singleton();
		const uint64_t t0 = time->get_ticks_usec();
		for (size_t k = 0; k < vertex_due.size(); k++) {
			if (k > 0 && time->get_ticks_usec() - t0 >= CHEM_VERTEX_BUDGET_USEC) break; // at least one a frame
			VoxelFragment *f = vertex_due[k].f;
			f->update_vertex_chemistry();
			f->look_ms = now;
			f->look_live = vertex_due[k].live;
		}
	}
}

VoxelWorld::FragSplit VoxelWorld::split_fragment(VoxelFragment &f) {
	FragSplit out;
	if (!f.core) return out;
	const dkv::FragmentCore::Split sp = f.core->split();
	out.slivers = sp.slivers;
	out.removed = sp.removed;
	if (sp.pieces.empty()) {
		f.refresh_state();
		return out;
	}
	dkv::Pose pp;
	if (!fragment_pose(f.id, pp)) pp = f.pose();
	Node3D *n = f.node3d();
	auto parent_piece = st->chem->latest.pieces.find((int)f.id);
	const bool stepped = parent_piece != st->chem->latest.pieces.end() && !parent_piece->second.cells.empty();
	for (size_t i = 0; i < sp.pieces.size(); i++) {
		Ref<VoxelFragment> piece;
		piece.instantiate();
		piece->core = sp.pieces[i];
		piece->grid = piece->core->grid(); // the piece's own local grid: same cell size as the world it came from
		piece->carved = true;
		piece->world = this;
		piece->id = next_fragment_id++;
		piece->refresh_state();
		piece->center = n ? n->get_global_transform().xform(Vector3(piece->com.x, piece->com.y, piece->com.z))
						  : gx().xform(Vector3(pp.to(piece->com).x, pp.to(piece->com).y, pp.to(piece->com).z));
		// The piece inherits the parent's state, cell by cell, from the snapshot that split it.
		std::vector<dkv::chem::SeedCell> seeds;
		const std::array<int, 3> off = sp.offsets[i];
		auto push_shifted = [&](const dkv::chem::SeedCell &sc) {
			dkv::chem::SeedCell t;
			t.x = sc.x - off[0]; t.y = sc.y - off[1]; t.z = sc.z - off[2];
			if (piece->core->vol.get(t.x, t.y, t.z).d < 128) return;
			for (int field = 0; field < dkv::chem::FIELD_COUNT; field++) t.v[field] = sc.v[field];
			seeds.push_back(t);
		};
		if (stepped) {
			for (const dkv::chem::SeedCell &sc : parent_piece->second.cells) push_shifted(sc);
		} else if (f.chem_put_seq != 0 && st->chem->latest.op_seq < f.chem_put_seq) {
			// Not stepped yet: the cells the parent was born with are its state (as merge_fragment does).
			for (const dkv::chem::SeedCell &sc : f.chem_seed) push_shifted(sc);
		}
		piece->chem_seed = seeds;
		fill_fragment_state(*piece.ptr(), seeds, *st->chem);
		st->chem->put_fragment((int)piece->id, piece->core, pp, std::move(seeds));
		piece->chem_put_seq = st->chem->queued_op_seq();
		st->frag_refs[piece->id] = piece;
		out.pieces.push_back(piece);
	}
	f.refresh_state();
	return out;
}

bool VoxelWorld::apply_fragment_chem(VoxelFragment &f) {
	if (!f.core) return false;
	if (f.core->solid_cells() == 0) {
		Dictionary r;
		r["changed"] = true;
		r["chemistry"] = true;
		r["empty"] = true;
		r["volume"] = 0.0;
		queue_fragment_job(Ref<VoxelFragment>(&f), r, {});
		burn_out(f);
		return true;
	}
	const float start = f.volume;
	const FragSplit sp = split_fragment(f);
	float kept = f.volume;
	for (const Ref<VoxelFragment> &p : sp.pieces) kept += p->volume;
	Dictionary r;
	r["changed"] = true;
	r["chemistry"] = true;
	r["volume"] = std::max(0.0f, start - kept);
	queue_fragment_job(Ref<VoxelFragment>(&f), r, sp.pieces);
	return f.core->solid_cells() == 0;
}

void VoxelWorld::burn_out(VoxelFragment &f) {
	release_fragment(Ref<VoxelFragment>(&f));
	f.volume = 0.0f;
	f.materials.clear();
	f.burning = false;
	f.burn = 0.0f;
	emit_signal("fragment_burned_out", Ref<VoxelFragment>(&f));
}

void VoxelWorld::process_fragment_remesh() {
	if (!st->vol) return;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	std::vector<uint64_t> ids;
	std::unordered_set<uint64_t> seen;
	for (const auto &kv : st->frag_dirty)
		if (kv.second && seen.insert(kv.first).second) ids.push_back(kv.first);
	for (uint64_t id : ids) {
		auto due = st->frag_chem_ms.find(id);
		if (due != st->frag_chem_ms.end() && now - due->second < CHEM_REMESH_MS) continue;
		auto it = st->frag_refs.find(id);
		if (it == st->frag_refs.end() || !it->second.is_valid()) {
			st->frag_dirty.erase(id);
			continue;
		}
		st->frag_chem_ms[id] = now;
		st->frag_dirty[id] = false;
		apply_fragment_chem(*it->second.ptr()); // may split, queue a job, or burn out (and erase the entry)
	}
}

// Marches the voxel field itself, so it works before (and beyond where) collision exists.
Dictionary VoxelWorld::raycast(Vector3 origin, Vector3 dir, float max_dist, bool hit_liquid) {
	ensure_volume();
	Dictionary d;
	if (!st->vol) return d;
	Vector3 o = gx().xform_inv(origin), dl = gx().basis.xform_inv(dir);
	dkv::RayHit h = st->vol->raycast({(float)o.x, (float)o.y, (float)o.z}, {(float)dl.x, (float)dl.y, (float)dl.z}, max_dist, hit_liquid);
	if (!h.hit) return d;
	d["position"] = gx().xform(Vector3(h.pos.x, h.pos.y, h.pos.z));
	d["normal"] = gx().basis.xform(Vector3(h.normal.x, h.normal.y, h.normal.z));
	d["material"] = h.material;
	return d;
}
bool VoxelWorld::is_in_liquid(Vector3 p) {
	ensure_volume();
	if (!st->vol) return false;
	p = gx().xform_inv(p);
	return st->vol->in_liquid({(float)p.x, (float)p.y, (float)p.z});
}
float VoxelWorld::get_liquid_level(Vector3 p) {
	ensure_volume();
	if (!st->vol) return NAN;
	p = gx().xform_inv(p);
	const float y = st->vol->liquid_level({(float)p.x, (float)p.y, (float)p.z});
	return std::isnan(y) ? y : (float)gx().xform(Vector3(p.x, y, p.z)).y; // ponytail: assumes the world is not tilted
}
Vector3 VoxelWorld::get_world_size() const {
	return st->vol ? Vector3(st->vol->bmax[0] - st->vol->bmin[0], st->vol->bmax[1] - st->vol->bmin[1], st->vol->bmax[2] - st->vol->bmin[2]) * (dkv::CHUNK * st->vol->cell) : Vector3();
}

float VoxelWorld::get_density(Vector3 p) {
	ensure_volume();
	p = gx().xform_inv(p);
	return st->vol ? st->vol->density({(float)p.x, (float)p.y, (float)p.z}) / 255.0f : 0.0f;
}

int VoxelWorld::add_element_sphere(Vector3 center, float radius, const Dictionary &values, float lifetime, float rate) {
	ensure_volume();
	ERR_FAIL_COND_V_MSG(lifetime <= 0.0f, -1, "VoxelWorld: add_element: lifetime must be > 0");
	const Vector3 l = gx().affine_inverse().xform(center);
	dkv::chem::Element e = element_values(values, lifetime, rate);
	e.shape = dkv::SPHERE;
	e.center = {(float)l.x, (float)l.y, (float)l.z};
	e.half = {(float)radius, (float)radius, (float)radius};
	return st->chem->add_element(e);
}

int VoxelWorld::add_element_box(const Transform3D &xf, Vector3 half, const Dictionary &values, float lifetime, float rate) {
	ensure_volume();
	ERR_FAIL_COND_V_MSG(lifetime <= 0.0f, -1, "VoxelWorld: add_element: lifetime must be > 0");
	const Transform3D l = gx().affine_inverse() * xf;
	const Basis b = l.basis.orthonormalized();
	dkv::chem::Element e = element_values(values, lifetime, rate);
	e.shape = dkv::BOX;
	e.center = {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z};
	e.half = {(float)half.x, (float)half.y, (float)half.z};
	for (int i = 0; i < 9; i++) e.basis[i] = (float)b[i / 3][i % 3]; // row-major, as shape_sdf reads it
	return st->chem->add_element(e);
}

void VoxelWorld::move_element(int id, const Transform3D &xf) {
	ensure_volume();
	const Transform3D l = gx().affine_inverse() * xf;
	const Basis b = l.basis.orthonormalized();
	float B[9];
	for (int i = 0; i < 9; i++) B[i] = (float)b[i / 3][i % 3];
	st->chem->move_element(id, {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z}, B);
}

void VoxelWorld::remove_element(int id) { st->chem->remove_element(id); }

Dictionary VoxelWorld::get_chemistry(Vector3 pos) {
	ensure_volume();
	Dictionary d;
	if (!st->vol) return d;
	const Vector3 l = gx().affine_inverse().xform(pos);
	const float cell = st->vol->cell;
	const int cx = (int)std::floor(l.x / cell), cy = (int)std::floor(l.y / cell), cz = (int)std::floor(l.z / cell);
	const dkv::ChemState::Snapshot &s = st->chem->latest;
	const int mat = dkv::mat_of(st->vol->get(cx, cy, cz));
	auto it = s.cells.find(dkv::chem::cell_key(cx, cy, cz));
	const bool has = it != s.cells.end();
	auto absolute = [&](int field) {
		float a = rest_value(*st->chem, mat, field);
		if (has) a += it->second.v[field];
		return a;
	};
	const bool burning = absolute(dkv::chem::F_burn) > 0.0f;
	d["temperature"] = absolute(dkv::chem::F_temperature);
	d["wetness"] = absolute(dkv::chem::F_wetness);
	// fire_strength is the strength while burning: a cell that merely holds an offer reads 0.
	d["fire_strength"] = burning ? absolute(dkv::chem::F_fire_strength) : 0.0f;
	d["burning"] = burning;
	d["charge"] = absolute(dkv::chem::F_charge);
	return d;
}

PackedVector3Array VoxelWorld::get_burning_points(const AABB &aabb, int max_points) {
	PackedVector3Array out;
	if (!st->chem || max_points <= 0) return out;
	const Transform3D x = gx();
	for (const Vector3 &p : st->chem->latest.burning) {
		const Vector3 g = x.xform(p);
		if (!aabb.has_point(g)) continue;
		out.push_back(g);
		if (out.size() >= max_points) break;
	}
	return out;
}

void VoxelWorld::set_flood_height(float v) { st->flood_height = v; }
void VoxelWorld::set_ambient_temperature(float v) { st->chem->set_ambient(v); }float VoxelWorld::get_ambient_temperature() const { return st->chem->props.ambient; }
void VoxelWorld::set_chemistry_rate(float v) { st->chem->set_rate(v); }
float VoxelWorld::get_chemistry_rate() const { return st->chem->get_rate(); }
void VoxelWorld::set_charge_speed(float v) { st->chem->set_charge_speed(v); }
float VoxelWorld::get_charge_speed() const { return st->chem->props.charge_speed; }

// One batch of transitions every 0.25 s: a forest fire would otherwise remesh the same chunks ten times a second.
static constexpr float CHEM_APPLY_SECONDS = 0.25f;
// A batch is drained a slice per frame: the worst run saw 1573 changes (4.3 ms) in one gather, so applying it
// whole was the largest remaining main-thread cost. 128 changes is ~0.35 ms a frame, and the worst batch
// drains in 13 frames, inside the 0.25 s until the next gather.
static constexpr size_t CHEM_APPLY_MAX = 128;
// A batch's chunks are version-bumped a few a frame: bumping every touched chunk at once queued all their
// remeshes and collision rebuilds (~1 ms each) on one frame, which was the fire benchmark's p99 tail.
static constexpr int CHEM_REMESH_MAX = 8;
// A burning chunk is edited again every 0.25 s batch; remeshing it every batch churns the renderer and its
// collision. A chunk waits 0.5 s (2 Hz) between chemistry remeshes; its queued change is never dropped, it is
// just applied a little later, so the final shape still lands.

void VoxelWorld::chem_process(double delta) {
	std::vector<dkv::chem::Zone> zones;
	if (st->chemistry_enabled)
		for (const dkv::WorldState::Viewer &v : st->active_viewers)
			zones.push_back({{v.pos.x, v.pos.y, v.pos.z}, v.chemistry_distance});
	st->chem->set_zones(zones);
	// The cube follows the viewer nearest the active camera, else the first viewer.
	const Camera3D *cam = is_inside_tree() ? get_viewport()->get_camera_3d() : nullptr;
	if (cam) {
		const Vector3 v = gx().affine_inverse().xform(cam->get_global_position());
		st->chem->set_focus({v.x, v.y, v.z}, true);
	} else {
		st->chem->set_focus({}, false);
	}
	const Vector3 world_up = gx().basis.inverse().xform(Vector3(0, 1, 0));
	st->chem->set_up({world_up.x, world_up.y, world_up.z});
	// VoxelWorld::flood_height is a global y; the SimSet's plane is in terrain-volume space.
	if (std::isnan(st->flood_height)) {
		st->chem->set_flood({}, NAN);
	} else {
		const Vector3 up = gx().basis.xform_inv(Vector3(0, 1, 0));
		st->chem->set_flood({up.x, up.y, up.z}, st->flood_height - gx().origin.y);
	}
	const bool took = st->chem->take(st->generation);
	if (took) { // a snapshot from another generation is dropped in take()
		for (const dkv::chem::CellChange &c : st->chem->latest.changes) st->chem->gathered.push_back({0, c});
		for (const auto &kv : st->chem->latest.fragment_changes)
			for (const dkv::chem::CellChange &c : kv.second) st->chem->gathered_frags.push_back({kv.first, c});
		st->chem->latest.changes.clear();
		st->chem->latest.fragment_changes.clear();
		// Fill already runs at 2 Hz (and at once on a new generation, cube position/side, or empty zones);
		// between fills `tex_changed` is false and the main thread keeps the cube it has.
		if (st->chem->latest.tex_changed) update_chemistry_texture();
	}
	process_fragments(took);
	st->chem->apply_t += (float)delta;
	if (st->chem->apply_t >= CHEM_APPLY_SECONDS) {
		// Fragment transitions never wait behind a terrain batch: they have their own queue. Each cell is queued
		// once, so the queue is bounded by the live fragment cells; the terrain keeps the one-gather swap.
		st->chem->frag_pending.insert(st->chem->frag_pending.end(), st->chem->gathered_frags.begin(), st->chem->gathered_frags.end());
		st->chem->gathered_frags.clear();
		if (st->chem->pending.empty()) { // one gathered terrain batch at a time
			st->chem->apply_t = 0.0f;
			st->chem->pending.swap(st->chem->gathered);
		}
	}
	drain_explosions();
	apply_chem_changes(); // at most CHEM_APPLY_MAX transitions, so one frame never pays the whole batch
	process_fragment_remesh(); // at most one fragment remesh per fragment per 0.5 s
	drain_chem_remesh(); // at most CHEM_REMESH_MAX chunks, so a batch's remeshes and collision rebuilds spread
}

void VoxelWorld::update_chemistry_texture() {
	const dkv::ChemState::Snapshot &s = st->chem->latest;
	if (s.tex_side <= 0) { // nobody is watching, or the world reset: no cube, so the shader reads rest
		st->chem_texture.unref();
		st->chem_origin = Vector3();
		st->chem_size = 0.0f;
		st->chem_tex_uploaded = false;
		dkv::push_chemistry_params(*st);
		return;
	}
	const int side = s.tex_side;
	// ponytail: one texture around the nearest viewer; one per viewer if split-screen arrives. Godot has no
	// partial 3D upload, so a changed snapshot re-uploads the whole cube.
	if (!st->chem_tex_uploaded || st->chem_tex_gen != s.gen || st->chem_tex_hash != s.tex_hash ||
			st->chem_texture.is_null() || st->chem_texture->get_width() != side) {
		const size_t slice_bytes = (size_t)side * side * 4;
		if ((int)st->chem_slices.size() != side) { // a new cube size: make the staging images once
			st->chem_slices.resize(side);
			st->chem_bytes.resize(side);
			for (int z = 0; z < side; z++) st->chem_slices[z] = Image::create(side, side, false, Image::FORMAT_RGBA8);
		}
		TypedArray<Ref<Image>> slices;
		slices.resize(side);
		for (int z = 0; z < side; z++) {
			PackedByteArray &bytes = st->chem_bytes[z];
			bytes.resize((int64_t)slice_bytes);
			memcpy(bytes.ptrw(), &s.tex[(size_t)z * slice_bytes], slice_bytes);
			st->chem_slices[z]->set_data(side, side, false, Image::FORMAT_RGBA8, bytes);
			slices[z] = st->chem_slices[z];
		}
		if (st->chem_texture.is_null()) st->chem_texture.instantiate();
		// Reuse the texture when only its content changed: create() allocates and re-uploads a new one, which
		// was the biggest chemistry cost on the main thread at ten changed snapshots a second.
		if (st->chem_texture->get_width() == side) st->chem_texture->update(slices);
		else st->chem_texture->create(Image::FORMAT_RGBA8, side, side, side, false, slices);
		st->chem_tex_uploaded = true;
		st->chem_tex_gen = s.gen;
		st->chem_tex_hash = s.tex_hash;
	}
	const float cell = st->vol ? st->vol->cell : st->cell_size;
	const Transform3D xf = gx();
	// The cube is axis-aligned in volume space; the shader maps world positions with one uniform scale.
	st->chem_origin = xf.xform(Vector3((float)s.tex_origin.x * cell, (float)s.tex_origin.y * cell, (float)s.tex_origin.z * cell));
	st->chem_size = side * cell * xf.basis.get_scale().x;
	dkv::push_chemistry_params(*st);
}

void VoxelWorld::apply_chem_changes() {
	// Either queue alone must drain: a lone fragment burning on inert terrain produces no terrain transitions, and
	// this is the only place `frag_pending` is consumed.
	if (!st->vol || (st->chem->pending.empty() && st->chem->frag_pending.empty())) return;
	dkv::ChemState &chem = *st->chem;
	// Fragment transitions first: a small fire must not wait behind a large terrain batch. Each queue is
	// bounded (one gather of terrain, one queued transition per fragment cell), so neither grows without limit.
	std::vector<dkv::ChemState::PendingChange> batch;
	const size_t nf = MIN(chem.frag_pending.size(), CHEM_APPLY_MAX);
	batch.insert(batch.end(), chem.frag_pending.begin(), chem.frag_pending.begin() + nf);
	chem.frag_pending.erase(chem.frag_pending.begin(), chem.frag_pending.begin() + nf);
	const size_t nt = MIN(chem.pending.size(), CHEM_APPLY_MAX - batch.size());
	batch.insert(batch.end(), chem.pending.begin(), chem.pending.begin() + nt);
	chem.pending.erase(chem.pending.begin(), chem.pending.begin() + nt);
	if (batch.empty()) return;
	const size_t n = batch.size();
	st->chem_max_batch = MAX(st->chem_max_batch, (int)n); // test hook
	for (const dkv::ChemState::PendingChange &pc : batch) { // where the fuses ran out, before the cells are gone
		if (!pc.c.exploded) continue;
		dkv::Vec3 p(pc.c.x * st->vol->cell, pc.c.y * st->vol->cell, pc.c.z * st->vol->cell);
		if (pc.fragment != 0) {
			auto it = st->frag_refs.find((uint64_t)pc.fragment);
			dkv::Pose pose;
			if (it == st->frag_refs.end() || !it->second.is_valid() || !it->second->core || !fragment_pose((uint64_t)pc.fragment, pose)) continue;
			p = pose.to(it->second->core->sample_pos(pc.c.x, pc.c.y, pc.c.z));
		}
		blasts.push_back({gx().xform(Vector3(p.x, p.y, p.z)), pc.c.from});
	}
	// Fragments first: their cells are applied to the live core, and the Task 2 split/remesh path follows.
	std::unordered_map<int, std::vector<dkv::chem::CellChange>> by_frag;
	std::vector<dkv::chem::CellChange> terrain;
	for (const dkv::ChemState::PendingChange &pc : batch) {
		if (pc.fragment == 0) terrain.push_back(pc.c);
		else by_frag[pc.fragment].push_back(pc.c);
	}
	for (const auto &kv : by_frag) {
		auto it = st->frag_refs.find((uint64_t)kv.first);
		if (it == st->frag_refs.end() || !it->second.is_valid() || !it->second->core) continue;
		const dkv::EditResult r = it->second->core->apply(kv.second);
		if (r.changed) st->frag_dirty[(uint64_t)kv.first] = true;
	}
	if (!terrain.empty()) {
		for (const dkv::chem::CellChange &c : terrain) {
			const int p[3] = {c.x, c.y, c.z};
			for (int i = 0; i < 3; i++) {
				chem.drain_min[i] = chem.drain_have ? MIN(chem.drain_min[i], p[i]) : p[i];
				chem.drain_max[i] = chem.drain_have ? MAX(chem.drain_max[i], p[i] + 1) : p[i] + 1;
			}
			chem.drain_have = true;
		}
		const dkv::EditResult r = st->vol->apply_cells(terrain);
		if (r.changed) {
			for (int i = 0; i < 3; i++) {
				chem.drain_cmin[i] = chem.drain_chunk_have ? MIN(chem.drain_cmin[i], r.cmin[i]) : r.cmin[i];
				chem.drain_cmax[i] = chem.drain_chunk_have ? MAX(chem.drain_cmax[i], r.cmax[i]) : r.cmax[i];
			}
			chem.drain_chunk_have = true;
			for (int i = 0; i < 256; i++) chem.drain_removed[i] += r.removed[i];
			chem.drain_changed = true;
		}
	}
	if (!chem.pending.empty()) return; // the rest next frame
	// The whole gathered batch is in: one edit for its union, as the single apply_cells call used to give.
	if (!chem.drain_changed) {
		chem.drain_have = false; // a stale batch: nothing to announce
		chem.drain_chunk_have = false;
		return;
	}
	// One queued bump per chunk for the whole batch: bumping on every slice would remesh the same chunk once
	// per slice while the worker still catches up with the previous version. The bumps themselves wait for
	// drain_chem_remesh(), a few chunks a frame.
	for (int z = chem.drain_cmin[2]; z <= chem.drain_cmax[2]; z++)
		for (int y = chem.drain_cmin[1]; y <= chem.drain_cmax[1]; y++)
			for (int x = chem.drain_cmin[0]; x <= chem.drain_cmax[0]; x++)
				if (find_chunk(x, y, z)) {
					const dkv::ChunkKey k(x, y, z);
					if (chem.remesh_set.insert(k).second) chem.remesh.push_back(k);
				}
	// shortcut: a chemistry edit does not reach the far levels; they regenerate from the generator when unloaded.
	Dictionary removed;
	float total = 0;
	const float vv = st->vol->cell * st->vol->cell * st->vol->cell;
	for (int i = 0; i < 256; i++)
		if (chem.drain_removed[i] > 0) {
			removed[i] = chem.drain_removed[i] * vv; // material id -> m^3
			total += chem.drain_removed[i] * vv;
		}
	const Vector3 l0(chem.drain_min[0] * st->vol->cell, chem.drain_min[1] * st->vol->cell, chem.drain_min[2] * st->vol->cell);
	const Vector3 l1(chem.drain_max[0] * st->vol->cell, chem.drain_max[1] * st->vol->cell, chem.drain_max[2] * st->vol->cell);
	Vector3 gmn(1e20f, 1e20f, 1e20f), gmx(-1e20f, -1e20f, -1e20f);
	for (int i = 0; i < 8; i++) { // all 8 corners, as do_edit() does, so a rotated world is covered
		const Vector3 p = gx().xform(Vector3(i & 1 ? l1.x : l0.x, i & 2 ? l1.y : l0.y, i & 4 ? l1.z : l0.z));
		gmn = gmn.min(p);
		gmx = gmx.max(p);
	}
	Dictionary out;
	out["changed"] = true;
	out["removed"] = removed;
	out["volume"] = total;
	out["chemistry"] = true;
	emit_signal("terrain_edited", AABB(gmn, gmx - gmn), out);
	chem.drain_have = false;
	chem.drain_chunk_have = false;
	chem.drain_changed = false;
	for (float &v : chem.drain_removed) v = 0.0f;
}

// A drum is many cells whose fuses run out together: they go off as one, at their middle, and what the blast does not
// remove is lit by it. A chain runs at most EXPLOSIONS_MAX links a frame.
static constexpr int EXPLOSIONS_MAX = 2;

void VoxelWorld::drain_explosions() {
	for (int n = 0; n < EXPLOSIONS_MAX && !blasts.empty(); n++) {
		const Blast first = blasts.front();
		const dkv::PhysicalProps p = st->physical[first.material];
		Vector3 sum;
		int count = 0;
		std::vector<Blast> rest;
		for (const Blast &b : blasts) {
			if (b.material != first.material || b.at.distance_to(first.at) > p.explosion_radius) {
				rest.push_back(b);
				continue;
			}
			sum += b.at;
			count++;
		}
		blasts.swap(rest);
		if (p.explosion_radius > 0.0f) explode(sum / (float)count, p.explosion_radius, p.explosion_power); // a handler may reset()
	}
}

void VoxelWorld::drain_chem_remesh() {
	if (!st->vol) return;
	dkv::ChemState &chem = *st->chem;
	const uint64_t now = Time::get_singleton()->get_ticks_msec();
	int bumped = 0;
	for (size_t i = 0; i < chem.remesh.size();) {
		const dkv::ChunkKey k = chem.remesh[i];
		dkv::WorldState::Chunk *ch = find_chunk(k.x, k.y, k.z);
		if (!ch) { // unloaded meanwhile: nothing to remesh
			chem.remesh_set.erase(k);
			chem.remesh[i] = chem.remesh.back();
			chem.remesh.pop_back();
			continue;
		}
		const bool due = ch->chem_remesh_ms == 0 || now - ch->chem_remesh_ms >= CHEM_REMESH_MS;
		if (bumped < CHEM_REMESH_MAX && due) {
			ch->version++;
			ch->chem_remesh_ms = now;
			st->rescan.push_back(k); // targeted scan, not a full pass over every loaded chunk
			chem.remesh_set.erase(k);
			chem.remesh[i] = chem.remesh.back();
			chem.remesh.pop_back();
			bumped++;
			continue;
		}
		i++;
	}
	st->chem_max_remesh = MAX(st->chem_max_remesh, bumped);
}

bool VoxelWorld::is_area_ready(const AABB &aabb, bool need_collision) {
	ensure_volume();
	if (!st->vol || st->workers.empty() || st->active_viewers.empty()) return false;
	if (st->need_scan || st->scan_left || !st->rescan.empty()) dkv::scan(*st); // finish the pass: a query wants it exact
	Transform3D inv = gx().affine_inverse();
	// The world node may be rotated: transform all 8 corners, as do_edit() does for terrain_edited.
	Vector3 lmin(1e20f, 1e20f, 1e20f), lmax(-1e20f, -1e20f, -1e20f);
	for (int i = 0; i < 8; i++) {
		Vector3 p = inv.xform(aabb.position + Vector3(i & 1 ? aabb.size.x : 0.0f, i & 2 ? aabb.size.y : 0.0f, i & 4 ? aabb.size.z : 0.0f));
		lmin = lmin.min(p);
		lmax = lmax.max(p);
	}
	const float cs = dkv::CHUNK * st->vol->cell;
	int cmin[3], cmax[3];
	for (int i = 0; i < 3; i++) {
		cmin[i] = (int)std::floor(lmin[i] / cs);
		cmax[i] = (int)std::floor((lmax[i] - 1e-4f) / cs);
		if (st->vol->bounded) {
			cmin[i] = MAX(cmin[i], st->vol->bmin[i]);
			cmax[i] = MIN(cmax[i], st->vol->bmax[i] - 1);
		}
	}
	const float hyst = cs * 0.5f;
	for (int z = cmin[2]; z <= cmax[2]; z++)
		for (int y = cmin[1]; y <= cmax[1]; y++)
			for (int x = cmin[0]; x <= cmax[0]; x++) {
				dkv::WorldState::Chunk *c = find_chunk(x, y, z);
				if (!c || c->gen_queued || c->queued || c->applied_version != c->version || c->lod < 0) return false;
				Vector3 center = c->offset + Vector3(0.5, 0.5, 0.5) * cs;
				float d = 0.0f;
				for (size_t v = 0; v < st->active_viewers.size(); v++) {
					float dist = st->active_viewers[v].pos.distance_to(center);
					if (v == 0 || dist < d) d = dist;
				}
				int lo = st->lod_at(d - hyst), hi = st->lod_at(d + hyst);
				int want = (c->lod == lo || c->lod == hi) ? c->lod : lo;
				if (c->lod != want) return false;
				if (need_collision && c->tris > 0 && (!c->collision || c->coll_dirty || !c->body.is_valid())) return false;
			}
	return true;
}
void VoxelWorld::set_lod_error(int lod, float e) {
	if (st->vol && lod >= 1 && lod <= 2) st->vol->lod_error[lod] = e;
}
int VoxelWorld::get_pending_count() {
	int colls = 0; // collision shapes still to build
	for (const dkv::ChunkKey &key : st->coll_queue)
		if (dkv::WorldState::Chunk *c = find_chunk(key.x, key.y, key.z)) colls += c->coll_dirty;
	std::lock_guard lk(st->qm);
	return (int)(st->jobs.size() + st->results.size() + st->pending.size()) + colls + (int)(frag_jobs.size() + frag_results.size());
}
Dictionary VoxelWorld::get_stats() {
	Dictionary d;
	d["triangles"] = st->stat_tris;
	d["water_instances"] = (int)st->water_chunks.size();
	d["water_triangles"] = st->stat_water_tris;
	d["meshes"] = st->stat_meshes;
	d["bodies"] = st->stat_bodies;
	d["chunks"] = (int64_t)(st->vol ? st->vol->chunk_count() : 0);
	int64_t far_chunks = 0;
	for (const dkv::WorldState::FarLevel &L : st->far) far_chunks += (int64_t)L.chunks.size();
	d["far_chunks"] = far_chunks;
	int64_t skirted = 0; // near meshes with skirts: only the ring that meets level 1
	for (const dkv::WorldState::Chunk &c : st->chunks) skirted += c.skirts && c.tris > 0;
	d["skirted_meshes"] = skirted;
	d["pending"] = get_pending_count();
	d["fragments"] = (int64_t)st->frag_refs.size();
	d["fragments_stepped"] = st->chem->last_stepped.load();
	d["chem_tick_ms"] = st->chem->tick_ms.load();
	d["chem_dt"] = st->chem->last_dt.load();
	d["chem_bytes"] = (int64_t)st->chem->latest.tex.size();
	d["mesh_ms"] = st->stat_jobs ? st->stat_ms / st->stat_jobs : 0.0;
	d["threads"] = (int)st->workers.size();
	return d;
}

void VoxelWorld::set_material(const Ref<Material> &m) {
	st->material = m;
	st->fragment_material.unref(); // copied from the old one
	for (dkv::WorldState::Chunk &c : st->chunks)
		if (c.mesh.is_valid()) RenderingServer::get_singleton()->mesh_surface_set_material(c.mesh, 0, m.is_valid() ? m->get_rid() : RID());
	dkv::apply_material_set(*st);
}
void VoxelWorld::set_water_material(const Ref<Material> &m) {
	st->water_material = m;
	RenderingServer *rs = RenderingServer::get_singleton();
	const RID rid = m.is_valid() ? m->get_rid() : RID();
	for (dkv::WorldState::Chunk &c : st->chunks)
		if (c.wmesh.is_valid()) rs->mesh_surface_set_material(c.wmesh, 0, rid);
	for (dkv::WorldState::FarLevel &L : st->far)
		for (auto &[key, c] : L.chunks)
			if (c.wmesh.is_valid()) rs->mesh_surface_set_material(c.wmesh, 0, rid);
}
void VoxelWorld::set_generator(const Ref<VoxelGenerator> &g) {
	st->generator = g;
	st->generator_class = g.is_valid() ? g->get_class() : String();
}
void VoxelWorld::_materials_changed() {
	dkv::apply_material_rules(*st);
	dkv::apply_material_set(*st);
}

void VoxelWorld::set_material_set(const Ref<VoxelMaterialSet> &s) {
	if (st->material_set.is_valid()) st->material_set->disconnect("changed", callable_mp(this, &VoxelWorld::_materials_changed));
	st->material_set = s;
	if (st->material_set.is_valid()) st->material_set->connect("changed", callable_mp(this, &VoxelWorld::_materials_changed));
	_materials_changed();
}
void VoxelWorld::set_lod1_distance(float v) { st->lod1_distance = v; st->need_scan = true; }
void VoxelWorld::set_lod2_distance(float v) { st->lod2_distance = v; st->need_scan = true; }
void VoxelWorld::set_collision_distance(float v) { st->collision_distance = v; st->need_scan = true; }
void VoxelWorld::set_collision_layer(uint32_t v) {
	st->collision_layer = v;
	for (dkv::WorldState::Chunk &c : st->chunks)
		if (c.body.is_valid()) PhysicsServer3D::get_singleton()->body_set_collision_layer(c.body, v);
}
