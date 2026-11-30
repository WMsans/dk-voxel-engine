// The Godot side of a live fragment: carving through the tracked body's transform, the mesh/box upload, and
// rewriting a CollisionObject3D's shapes. The voxels themselves live in the Godot-free FragmentCore.
#include "voxel_fragment.h"
#include "voxel_world.h"
#include "voxel_chemistry.h"

#include <godot_cpp/classes/box_shape3d.hpp>
#include <godot_cpp/classes/collision_object3d.hpp>
#include <godot_cpp/classes/collision_shape3d.hpp>
#include <godot_cpp/classes/convex_polygon_shape3d.hpp>
#include <godot_cpp/classes/node3d.hpp>
#include <godot_cpp/classes/physics_material.hpp>
#include <godot_cpp/classes/physics_server3d.hpp>
#include <godot_cpp/classes/rigid_body3d.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/classes/shape3d.hpp>
#include <godot_cpp/core/object.hpp>
#include <godot_cpp/variant/utility_functions.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace godot;

namespace {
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

// One fragment sample's absolute field values: the material's rest plus the snapshot's deviation, as
// get_chemistry reports them. `piece` is the fragment's snapshot entry (null when at rest or before its first tick).
void absolute_fields(const dkv::ChemState &chem, const dkv::ChemState::Snapshot::Piece *piece,
		int mat, uint64_t key, float out[dkv::chem::FIELD_COUNT]) {
	const dkv::chem::MaterialProps &mp = chem.props.props[mat];
	const dkv::chem::World w{chem.props.ambient, chem.props.charge_speed, 0};
	const dkv::chem::SeedCell *sc = piece ? piece->find(key) : nullptr;
	for (int f = 0; f < dkv::chem::FIELD_COUNT; f++) {
		out[f] = dkv::chem::FIELDS[f]->rest ? dkv::chem::FIELDS[f]->rest(mp, w) : 0.0f;
		if (sc) out[f] += sc->v[f];
	}
}

// The pinned RGBA8 encoding of one sample, as the shader cube's texels use it.
void chem_bytes(const float v[dkv::chem::FIELD_COUNT], uint8_t out[4]) {
	out[0] = dkv::chem_tex::temperature(v[dkv::chem::F_temperature]);
	out[1] = dkv::chem_tex::unit(v[dkv::chem::F_wetness]);
	out[2] = dkv::chem_tex::fire(v[dkv::chem::F_burn], v[dkv::chem::F_fire_strength]);
	out[3] = dkv::chem_tex::unit(v[dkv::chem::F_charge]);
}

const dkv::ChemState::Snapshot::Piece *snapshot_piece(const dkv::ChemState &chem, uint64_t id) {
	auto it = chem.latest.pieces.find((int)id);
	return it == chem.latest.pieces.end() ? nullptr : &it->second;
}
} // namespace

void VoxelFragment::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_mesh"), &VoxelFragment::get_mesh);
	ClassDB::bind_method(D_METHOD("get_center"), &VoxelFragment::get_center);
	ClassDB::bind_method(D_METHOD("get_volume"), &VoxelFragment::get_volume);
	ClassDB::bind_method(D_METHOD("get_materials"), &VoxelFragment::get_materials);
	ClassDB::bind_method(D_METHOD("get_temperature"), &VoxelFragment::get_temperature);
	ClassDB::bind_method(D_METHOD("get_wetness"), &VoxelFragment::get_wetness);
	ClassDB::bind_method(D_METHOD("get_charge"), &VoxelFragment::get_charge);
	ClassDB::bind_method(D_METHOD("is_burning"), &VoxelFragment::is_burning);
	ClassDB::bind_method(D_METHOD("get_vertex_chemistry"), &VoxelFragment::get_vertex_chemistry);
	ClassDB::bind_method(D_METHOD("get_chemistry", "global_pos"), &VoxelFragment::get_chemistry);
	ClassDB::bind_method(D_METHOD("get_center_of_mass"), &VoxelFragment::get_center_of_mass);
	ClassDB::bind_method(D_METHOD("get_collision_boxes"), &VoxelFragment::get_collision_boxes);
	ClassDB::bind_method(D_METHOD("get_density", "global_pos"), &VoxelFragment::get_density);
	ClassDB::bind_method(D_METHOD("dig_sphere", "global_center", "radius", "power"), &VoxelFragment::dig_sphere, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("dig_box", "global_xf", "half", "power", "sharp"), &VoxelFragment::dig_box, DEFVAL(0), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("impact", "global_pos", "impulse"), &VoxelFragment::impact);
	ClassDB::bind_method(D_METHOD("get_mass"), &VoxelFragment::get_mass);
	ClassDB::bind_method(D_METHOD("get_friction"), &VoxelFragment::get_friction);
	ClassDB::bind_method(D_METHOD("get_bounce"), &VoxelFragment::get_bounce);
	ClassDB::bind_method(D_METHOD("get_material", "global_pos"), &VoxelFragment::get_material);
	ClassDB::bind_method(D_METHOD("update_body", "body", "physics"), &VoxelFragment::update_body, DEFVAL(false));
}

PackedByteArray VoxelFragment::get_vertex_chemistry() const {
	PackedByteArray out;
	const int nv = (int)chem_cells.size();
	if (chem_stride <= 0 || chem_attr.size() != (int64_t)nv * chem_stride) return out;
	out.resize((int64_t)nv * 4);
	const uint8_t *a = chem_attr.ptr();
	uint8_t *w = out.ptrw();
	for (int i = 0; i < nv; i++) memcpy(w + (size_t)i * 4, a + (size_t)i * chem_stride + chem_aoff, 4);
	return out;
}

Dictionary VoxelFragment::get_chemistry(Vector3 global_pos) const {
	Dictionary d;
	if (!core || !world || !node3d()) return d;
	const Vector3 l = to_local().xform(global_pos);
	const float cell = core->vol.cell;
	const int x = (int)std::floor((l.x - core->origin.x) / cell);
	const int y = (int)std::floor((l.y - core->origin.y) / cell);
	const int z = (int)std::floor((l.z - core->origin.z) / cell);
	const int mat = dkv::mat_of(core->vol.get(x, y, z));
	const dkv::ChemState &chem = *world->st->chem;
	float v[dkv::chem::FIELD_COUNT];
	absolute_fields(chem, snapshot_piece(chem, id), mat, dkv::chem::cell_key(x, y, z), v);
	const bool burning = v[dkv::chem::F_burn] > 0.0f;
	d["temperature"] = v[dkv::chem::F_temperature];
	d["wetness"] = v[dkv::chem::F_wetness];
	d["fire_strength"] = burning ? v[dkv::chem::F_fire_strength] : 0.0f;
	d["burning"] = burning;
	d["charge"] = v[dkv::chem::F_charge];
	return d;
}

Node3D *VoxelFragment::node3d() const {
	return Object::cast_to<Node3D>(ObjectDB::get_instance(node));
}

dkv::Pose VoxelFragment::pose() const {
	dkv::Pose p;
	Node3D *n = node3d();
	if (!world || !n) return p;
	const Transform3D l = world->gx().affine_inverse() * n->get_global_transform();
	const Basis b = l.basis.orthonormalized(); // a body's scale is not a voxel scale
	p.t = {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z};
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 3; j++) p.b[i * 3 + j] = (float)b[i][j];
	return p;
}

// Global -> local: pose maps local -> volume, world->gx() maps volume -> global.
Transform3D VoxelFragment::to_local() const {
	const dkv::Pose p = pose();
	Basis pb;
	for (int i = 0; i < 3; i++) pb.rows[i] = Vector3(p.b[i * 3], p.b[i * 3 + 1], p.b[i * 3 + 2]);
	const Transform3D pt(pb, Vector3(p.t.x, p.t.y, p.t.z));
	return pt.affine_inverse() * world->gx().affine_inverse();
}

int VoxelFragment::get_material(Vector3 global_pos) const {
	if (!core || !world || !node3d()) return -1;
	const Vector3 l = to_local().xform(global_pos);
	bool any[256];
	std::fill(any, any + 256, true);
	int c[3];
	if (!dkv::nearest_cell(core->vol, dkv::Vec3((float)l.x, (float)l.y, (float)l.z) - core->origin, any, c)) return -1;
	return dkv::mat_of(core->vol.get(c[0], c[1], c[2]));
}

Dictionary VoxelFragment::impact(Vector3 global_pos, float impulse) {
	Dictionary out;
	out["changed"] = false;
	out["removed"] = Dictionary();
	out["volume"] = 0.0;
	out["empty"] = false;
	if (!core || !world || !node3d()) return out;
	const dkv::PhysicalProps *phys = world->st->physical;
	bool want[256];
	for (int i = 0; i < 256; i++) want[i] = phys[i].shatter_impulse > 0.0f && impulse >= phys[i].shatter_impulse;
	const Vector3 l = to_local().xform(global_pos);
	int c[3];
	if (!dkv::nearest_cell(core->vol, dkv::Vec3((float)l.x, (float)l.y, (float)l.z) - core->origin, want, c)) return out;
	const uint8_t m = dkv::mat_of(core->vol.get(c[0], c[1], c[2]));
	std::vector<dkv::chem::CellChange> changes;
	for (const std::array<int, 3> &q : dkv::connected_cells(core->vol, c[0], c[1], c[2], phys[m].shatter_radius / core->vol.cell))
		changes.push_back({q[0], q[1], q[2], m, dkv::chem::REMOVE});
	const dkv::EditResult r = core->apply(changes);
	if (!r.changed) return out;
	out = finish_edit(r);
	world->emit_signal("shattered", global_pos, (int)m, out["volume"], this);
	return out;
}

Vector3 VoxelFragment::get_center_of_mass() const {
	return Vector3(com.x, com.y, com.z);
}

TypedArray<AABB> VoxelFragment::get_collision_boxes() const {
	TypedArray<AABB> out;
	for (const dkv::LocalBox &b : boxes) {
		const Vector3 mn(b.min.x, b.min.y, b.min.z), mx(b.max.x, b.max.y, b.max.z);
		out.push_back(AABB(mn, mx - mn));
	}
	return out;
}

float VoxelFragment::get_density(Vector3 global_pos) const {
	if (!core || !world || !node3d()) return 0.0f;
	const Vector3 l = to_local().xform(global_pos);
	// core->vol is indexed in volume coordinates; the fragment's local frame is shifted by origin.
	const dkv::Vec3 q = {(float)l.x - core->origin.x, (float)l.y - core->origin.y, (float)l.z - core->origin.z};
	return core->vol.density(q) / 255.0f;
}

void VoxelFragment::refresh_state(const dkv::PhysicalProps *props) {
	if (!core) return;
	if (!props && world) props = world->st->physical;
	dkv::Vec3 c;
	float per[256] = {};
	volume = core->solid(c, per);
	com = c;
	materials.clear();
	float mass_sum = 0.0f, slide = 0.0f, spring = 0.0f, all = 0.0f;
	for (int i = 0; i < 256; i++) {
		if (!(per[i] > 0.0f)) continue;
		materials[i] = per[i];
		if (!props) continue;
		all += per[i];
		mass_sum += per[i] * props[i].density;
		slide += per[i] * props[i].friction;
		spring += per[i] * props[i].bounce;
	}
	if (!props) return; // no world to ask: what it was made of last stands
	mass = mass_sum;
	friction = all > 0.0f ? slide / all : 1.0f;
	bounce = all > 0.0f ? spring / all : 0.0f;
}

void VoxelFragment::set_mesh_data(const dkv::MeshData &m) {
	const int nv = (int)(m.pos.size() / 3);
	mesh.instantiate();
	chem_attr = PackedByteArray();
	chem_cells.clear();
	chem_mats.clear();
	chem_stride = chem_coff = chem_aoff = 0;
	if (nv == 0 || m.idx.empty()) return; // an emptied fragment has no surface (and no error)
	PackedVector3Array pos, nrm;
	PackedColorArray col;
	PackedInt32Array idx;
	pos.resize(nv);
	nrm.resize(nv);
	col.resize(nv);
	idx.resize((int64_t)m.idx.size());
	for (int i = 0; i < nv; i++) {
		pos[i] = Vector3(m.pos[i * 3], m.pos[i * 3 + 1], m.pos[i * 3 + 2]);
		nrm[i] = Vector3(m.nrm[i * 3], m.nrm[i * 3 + 1], m.nrm[i * 3 + 2]);
		// +0.5: Godot truncates when it packs colours to bytes, and r and g are material ids
		col[i] = Color((m.col[i * 4] + 0.5f) / 255.0f, (m.col[i * 4 + 1] + 0.5f) / 255.0f,
				(m.col[i * 4 + 2] + 0.5f) / 255.0f, (m.col[i * 4 + 3] + 0.5f) / 255.0f);
	}
	if (!m.idx.empty()) memcpy(idx.ptrw(), m.idx.data(), m.idx.size() * sizeof(int32_t));
	// Each vertex takes the state of its nearest solid sample: the snapshot and the queries are keyed by the
	// sample, not by the interpolated surface point. A mesher vertex sits inside its cell, so the solid sample
	// next to it is one of that cell's eight corners.
	PackedByteArray custom;
	custom.resize((int64_t)nv * 4);
	chem_cells.assign(nv, 0);
	chem_mats.assign(nv, 0);
	if (core) { // the mapping needs only the core; a fragment is usually meshed before it is tracked
		std::vector<dkv::Voxel> samples;
		int nx = 0, ny = 0;
		core->samples(samples, nx, ny);
		const int nz = nx > 0 ? (int)(samples.size() / ((size_t)nx * ny)) : 0;
		const float cell = core->vol.cell;
		const dkv::ChemState *chem = world ? world->st->chem.get() : nullptr;
		const auto *piece = chem ? snapshot_piece(*chem, id) : nullptr;
		uint8_t *cw = custom.ptrw();
		for (int i = 0; i < nv; i++) {
			const float lx = m.pos[i * 3] - core->origin.x, ly = m.pos[i * 3 + 1] - core->origin.y, lz = m.pos[i * 3 + 2] - core->origin.z;
			const int cx = (int)std::floor(lx / cell), cy = (int)std::floor(ly / cell), cz = (int)std::floor(lz / cell);
			float best = 3e38f;
			int bx = -1, by = -1, bz = -1;
			for (int dz = 0; dz <= 1; dz++)
				for (int dy = 0; dy <= 1; dy++)
					for (int dx = 0; dx <= 1; dx++) {
						const int x = cx + dx, y = cy + dy, z = cz + dz;
						if (x < 0 || y < 0 || z < 0 || x >= nx || y >= ny || z >= nz) continue;
						if (samples[(size_t)x + (size_t)nx * (y + (size_t)ny * z)].d < 128) continue; // air
						const float ax = x * cell - lx, ay = y * cell - ly, az = z * cell - lz;
						const float d = ax * ax + ay * ay + az * az;
						if (d < best) {
							best = d;
							bx = x, by = y, bz = z;
						}
					}
			if (bx < 0) continue; // no solid corner: zero bytes, which is rest for every look
			chem_cells[i] = dkv::chem::cell_key(bx, by, bz);
			chem_mats[i] = dkv::mat_of(samples[(size_t)bx + (size_t)nx * (by + (size_t)ny * bz)]);
			if (!chem) continue; // untracked: no snapshot to read, and zero is rest
			float v[dkv::chem::FIELD_COUNT];
			absolute_fields(*chem, piece, chem_mats[i], chem_cells[i], v);
			chem_bytes(v, cw + (size_t)i * 4);
		}
	}
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = pos;
	arrays[Mesh::ARRAY_NORMAL] = nrm;
	arrays[Mesh::ARRAY_COLOR] = col;
	arrays[Mesh::ARRAY_CUSTOM0] = custom;
	arrays[Mesh::ARRAY_INDEX] = idx;
	// RGBA8 unorm, the pinned chemistry encoding: CUSTOM0 is a colour byte per channel, not a float to decode.
	mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays, Array(), Dictionary(),
			(BitField<Mesh::ArrayFormat>)((int64_t)Mesh::ARRAY_CUSTOM_RGBA8_UNORM << Mesh::ARRAY_FORMAT_CUSTOM0_SHIFT));
	// The attribute stream shares one buffer with the colours, and a region update must write all of it, so keep
	// a copy: a refresh then changes only the chemistry bytes.
	RenderingServer *rs = RenderingServer::get_singleton();
	const int64_t fmt = (int64_t)mesh->surface_get_format(0);
	chem_stride = (int)rs->mesh_surface_get_format_attribute_stride(fmt, nv);
	chem_coff = (int)rs->mesh_surface_get_format_offset(fmt, nv, RenderingServer::ARRAY_COLOR);
	chem_aoff = (int)rs->mesh_surface_get_format_offset(fmt, nv, RenderingServer::ARRAY_CUSTOM0);
	chem_attr.resize((int64_t)nv * chem_stride);
	uint8_t *aw = chem_attr.ptrw();
	memset(aw, 0, (size_t)chem_attr.size());
	for (int i = 0; i < nv; i++) {
		memcpy(aw + (size_t)i * chem_stride + chem_coff, &m.col[i * 4], 4);
		memcpy(aw + (size_t)i * chem_stride + chem_aoff, custom.ptr() + (size_t)i * 4, 4);
	}
}

void VoxelFragment::update_vertex_chemistry() {
	const int nv = (int)chem_cells.size();
	if (!core || !world || nv == 0 || !mesh.is_valid() || chem_stride <= 0) return;
	if (chem_attr.size() != (int64_t)nv * chem_stride) return; // no layout (an older mesh) or an empty surface
	const dkv::ChemState &chem = *world->st->chem;
	const auto *piece = snapshot_piece(chem, id);
	uint8_t *aw = chem_attr.ptrw();
	for (int i = 0; i < nv; i++) {
		float v[dkv::chem::FIELD_COUNT];
		absolute_fields(chem, piece, chem_mats[i], chem_cells[i], v);
		chem_bytes(v, aw + (size_t)i * chem_stride + chem_aoff);
	}
	RenderingServer::get_singleton()->mesh_surface_update_attribute_region(mesh->get_rid(), 0, 0, chem_attr);
}

Dictionary VoxelFragment::dig_sphere(Vector3 global_center, float radius, int power) {
	return dig(dkv::SPHERE, Transform3D(Basis(), global_center), Vector3(radius, radius, radius), power, false);
}

Dictionary VoxelFragment::dig_box(const Transform3D &global_xf, Vector3 half, int power, bool sharp) {
	return dig(dkv::BOX, global_xf, half, power, sharp);
}

Dictionary VoxelFragment::dig(dkv::Shape s, const Transform3D &global_xf, Vector3 half, int power, bool sharp) {
	Dictionary out;
	out["changed"] = false;
	out["removed"] = Dictionary();
	out["volume"] = 0.0;
	out["empty"] = false;
	Node3D *n = node3d();
	if (!core || !world || !n) {
		UtilityFunctions::push_error("VoxelFragment: dig needs a fragment tracked to a body in a VoxelWorld");
		return out;
	}
	const Transform3D l = to_local() * global_xf;
	const Basis b = l.basis.orthonormalized();
	const float B[9] = {(float)b[0][0], (float)b[0][1], (float)b[0][2],
			(float)b[1][0], (float)b[1][1], (float)b[1][2],
			(float)b[2][0], (float)b[2][1], (float)b[2][2]};
	const dkv::EditResult r = core->dig(s, {(float)l.origin.x, (float)l.origin.y, (float)l.origin.z},
			{(float)half.x, (float)half.y, (float)half.z}, B, power, sharp);
	if (!r.changed) {
		out["empty"] = core->solid_cells() == 0;
		return out;
	}
	return finish_edit(r);
}

Dictionary VoxelFragment::finish_edit(const dkv::EditResult &r) {
	Dictionary out;
	const float start = volume; // before the cut, for the volume the result reports
	const VoxelWorld::FragSplit sp = world->split_fragment(*this);
	const std::vector<Ref<VoxelFragment>> &pieces = sp.pieces;
	carved = true;
	version++;

	const float vv = core->vol.cell * core->vol.cell * core->vol.cell;
	Dictionary removed;
	float rm_total = 0.0f;
	for (int i = 0; i < 256; i++)
		if (r.removed[i] > 0.0f) {
			removed[i] = r.removed[i] * vv;
			rm_total += r.removed[i] * vv;
		}
	// Slivers the split deleted are removed too, so volume is conserved.
	for (int i = 0; i < 256; i++) {
		const float sv = sp.slivers[i] + sp.removed[i];
		if (sv > 0.0f) {
			removed[i] = (float)removed.get(i, 0.0) + sv;
			rm_total += sv;
		}
	}
	// The result's volume is what actually left the fragment: the cut's voxel count and the density-weighted
	// solid() disagree at the boundary band, and the test (and debris) want the real loss.
	float kept = volume;
	for (const Ref<VoxelFragment> &p : pieces) kept += p->volume;
	const float lost = std::max(0.0f, start - kept);
	if (rm_total > 0.0f && lost > 0.0f) {
		const float scale = lost / rm_total;
		const Array keys = removed.keys();
		for (int i = 0; i < keys.size(); i++) removed[keys[i]] = (float)removed[keys[i]] * scale;
	} else if (lost > 0.0f) {
		removed[dominant_material(materials)] = lost;
	}
	out["changed"] = true;
	out["removed"] = removed;
	out["volume"] = lost;
	out["empty"] = core->solid_cells() == 0;
	world->queue_fragment_job(Ref<VoxelFragment>(this), out, pieces);
	return out;
}

void VoxelFragment::update_body(CollisionObject3D *body, bool physics) {
	ERR_FAIL_COND(!body || !core);
	PhysicsServer3D *ps = PhysicsServer3D::get_singleton();
	const RID rid = body->get_rid();
	const RID space = ps->body_get_space(rid);
	ps->body_set_space(rid, RID()); // no physics step may see the shapes half-rewritten
	// Keep the game's CollisionShape3D children; drop the owners this method made last time (owner = body).
	const PackedInt32Array owners = body->get_shape_owners();
	for (int i = 0; i < owners.size(); i++) {
		const Object *o = body->shape_owner_get_owner(owners[i]);
		if (Object::cast_to<CollisionShape3D>(o) == nullptr) body->remove_shape_owner(owners[i]);
	}
	if (!carved) { // uncarved: the hull from the mesh; the first dig switches to boxes for good
		if (mesh.is_valid() && mesh->get_surface_count() > 0) {
			const Ref<Shape3D> hull = mesh->create_convex_shape();
			if (hull.is_valid()) {
				const uint32_t owner = body->create_shape_owner(body);
				body->shape_owner_add_shape(owner, hull);
			}
		}
	} else {
		for (const dkv::LocalBox &b : boxes) {
			Ref<BoxShape3D> bs;
			bs.instantiate();
			bs->set_size(Vector3(b.max.x - b.min.x, b.max.y - b.min.y, b.max.z - b.min.z));
			const uint32_t owner = body->create_shape_owner(body);
			body->shape_owner_set_transform(owner, Transform3D(Basis(),
					Vector3((b.min.x + b.max.x) * 0.5f, (b.min.y + b.max.y) * 0.5f, (b.min.z + b.max.z) * 0.5f)));
			body->shape_owner_add_shape(owner, bs);
		}
	}
	RigidBody3D *rigid = physics ? Object::cast_to<RigidBody3D>(body) : nullptr;
	if (rigid && mass > 0.0f) {
		rigid->set_mass(mass);
		rigid->set_center_of_mass_mode(RigidBody3D::CENTER_OF_MASS_MODE_CUSTOM);
		rigid->set_center_of_mass(get_center_of_mass());
		Ref<PhysicsMaterial> pm = rigid->get_physics_material_override();
		if (pm.is_null()) pm.instantiate();
		pm->set_friction(friction);
		pm->set_bounce(bounce);
		rigid->set_physics_material_override(pm);
	}
	ps->body_set_space(rid, space);
}