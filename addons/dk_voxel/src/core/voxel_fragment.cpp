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
#include <godot_cpp/classes/physics_server3d.hpp>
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
	ClassDB::bind_method(D_METHOD("get_chem_color"), &VoxelFragment::get_chem_color);
	ClassDB::bind_method(D_METHOD("get_chemistry", "global_pos"), &VoxelFragment::get_chemistry);
	ClassDB::bind_method(D_METHOD("get_center_of_mass"), &VoxelFragment::get_center_of_mass);
	ClassDB::bind_method(D_METHOD("get_collision_boxes"), &VoxelFragment::get_collision_boxes);
	ClassDB::bind_method(D_METHOD("get_density", "global_pos"), &VoxelFragment::get_density);
	ClassDB::bind_method(D_METHOD("dig_sphere", "global_center", "radius", "power"), &VoxelFragment::dig_sphere, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("dig_box", "global_xf", "half", "power", "sharp"), &VoxelFragment::dig_box, DEFVAL(0), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("update_body", "body"), &VoxelFragment::update_body);
}

Color VoxelFragment::get_chem_color() const {
	return Color::from_rgba8(dkv::chem_tex::temperature(temperature), dkv::chem_tex::unit(wetness),
			dkv::chem_tex::fire(burning ? 1.0f : 0.0f, fire_strength), dkv::chem_tex::unit(charge));
}

Dictionary VoxelFragment::get_chemistry(Vector3 global_pos) const {
	Dictionary d;
	if (!core || !world || !node3d()) return d;
	const dkv::Pose p = pose();
	Basis pb;
	for (int i = 0; i < 3; i++) pb.rows[i] = Vector3(p.b[i * 3], p.b[i * 3 + 1], p.b[i * 3 + 2]);
	const Transform3D pt(pb, Vector3(p.t.x, p.t.y, p.t.z));
	const Vector3 l = (pt.affine_inverse() * world->gx().affine_inverse()).xform(global_pos);
	const float cell = core->vol.cell;
	const int x = (int)std::floor((l.x - core->origin.x) / cell);
	const int y = (int)std::floor((l.y - core->origin.y) / cell);
	const int z = (int)std::floor((l.z - core->origin.z) / cell);
	const int mat = dkv::mat_of(core->vol.get(x, y, z));
	const dkv::ChemState &chem = *world->st->chem;
	auto it = chem.latest.fragment_cells.find((int)id);
	const bool has = it != chem.latest.fragment_cells.end() && it->second.count(dkv::chem::cell_key(x, y, z)) > 0;
	const dkv::chem::World w{chem.props.ambient, chem.props.charge_speed, 0};
	auto absolute = [&](int field) {
		const dkv::chem::MaterialProps &mp = chem.props.props[mat];
		float a = dkv::chem::FIELDS[field]->rest ? dkv::chem::FIELDS[field]->rest(mp, w) : 0.0f;
		if (has) a += it->second.at(dkv::chem::cell_key(x, y, z)).v[field];
		return a;
	};
	const bool burning = absolute(dkv::chem::F_burn) > 0.0f;
	d["temperature"] = absolute(dkv::chem::F_temperature);
	d["wetness"] = absolute(dkv::chem::F_wetness);
	d["fire_strength"] = burning ? absolute(dkv::chem::F_fire_strength) : 0.0f;
	d["burning"] = burning;
	d["charge"] = absolute(dkv::chem::F_charge);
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
	// local = pose^-1 * gx^-1 * global
	const dkv::Pose p = pose();
	Basis pb;
	for (int i = 0; i < 3; i++) pb.rows[i] = Vector3(p.b[i * 3], p.b[i * 3 + 1], p.b[i * 3 + 2]);
	const Transform3D pt(pb, Vector3(p.t.x, p.t.y, p.t.z));
	const Vector3 l = (pt.affine_inverse() * world->gx().affine_inverse()).xform(global_pos);
	// core->vol is indexed in volume coordinates; the fragment's local frame is shifted by origin.
	const dkv::Vec3 q = {(float)l.x - core->origin.x, (float)l.y - core->origin.y, (float)l.z - core->origin.z};
	return core->vol.density(q) / 255.0f;
}

void VoxelFragment::refresh_state() {
	if (!core) return;
	dkv::Vec3 c;
	float per[256] = {};
	volume = core->solid(c, per);
	com = c;
	materials.clear();
	for (int i = 0; i < 256; i++)
		if (per[i] > 0.0f) materials[i] = per[i];
}

void VoxelFragment::set_mesh_data(const dkv::MeshData &m) {
	const int nv = (int)(m.pos.size() / 3);
	mesh.instantiate();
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
	Array arrays;
	arrays.resize(Mesh::ARRAY_MAX);
	arrays[Mesh::ARRAY_VERTEX] = pos;
	arrays[Mesh::ARRAY_NORMAL] = nrm;
	arrays[Mesh::ARRAY_COLOR] = col;
	arrays[Mesh::ARRAY_INDEX] = idx;
	mesh->add_surface_from_arrays(Mesh::PRIMITIVE_TRIANGLES, arrays);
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
	// Global -> local: pose maps local -> volume, world->gx() maps volume -> global.
	const dkv::Pose p = pose();
	Basis pb;
	for (int i = 0; i < 3; i++) pb.rows[i] = Vector3(p.b[i * 3], p.b[i * 3 + 1], p.b[i * 3 + 2]);
	const Transform3D pt(pb, Vector3(p.t.x, p.t.y, p.t.z));
	const Transform3D l = (pt.affine_inverse() * world->gx().affine_inverse()) * global_xf;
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

void VoxelFragment::update_body(CollisionObject3D *body) {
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
	ps->body_set_space(rid, space);
}