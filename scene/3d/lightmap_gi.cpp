/**************************************************************************/
/*  lightmap_gi.cpp                                                       */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#include "lightmap_gi.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/config_file.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/math/delaunay_3d.h"
#include "core/math/geometry_3d.h"
#include "core/object/class_db.h"
#include "core/object/object.h"
#include "core/os/os.h"
#include "core/templates/hash_map.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/lightmap_probe.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/resources/camera_attributes.h"
#include "scene/resources/environment.h"
#include "scene/resources/image_texture.h"
#include "scene/resources/material.h"
#include "scene/resources/sky.h"
#include "servers/rendering/light_energy.h"
#include "servers/rendering/rendering_server.h"

#include "modules/modules_enabled.gen.h" // IWYU pragma: keep. For lightmapper_rd.

#ifdef MODULE_LIGHTMAPPER_RD_ENABLED
#include "servers/display/display_server.h"
#endif

namespace {
// Only accelerates candidate lookup: the original approximate comparison and
// lowest matching plane index remain authoritative, including opposite normals.
class ProbePlaneIndex {
	HashMap<Vector3i, LocalVector<uint32_t>> buckets;

	static Vector3i key(const Plane &p_plane) {
		const double cell = double(CMP_EPSILON) * 4.0;
		// log(1 + |d|) bounds relative-tolerance matches at large distances and
		// absolute-tolerance matches near zero without enormous integer cells.
		const double distance = double(p_plane.d);
		const double signed_distance = (distance < 0.0 ? -1.0 : 1.0) * Math::log(1.0 + Math::abs(distance));
		return Vector3i(int32_t(Math::floor(double(p_plane.normal.x) / cell)), int32_t(Math::floor(double(p_plane.normal.y) / cell)), int32_t(Math::floor(signed_distance / cell)));
	}

public:
	int get_or_insert(const Plane &p_plane, LocalVector<Plane> &r_planes) {
		// Common axis-aligned planes often live near the start of the array.
		const uint32_t prefix = MIN(uint32_t(16), r_planes.size());
		for (uint32_t i = 0; i < prefix; i++) {
			if (r_planes[i].is_equal_approx_any_side(p_plane)) {
				return i;
			}
		}
		uint32_t match = UINT32_MAX;
		if (r_planes.size() < 128 || !p_plane.is_finite()) {
			for (uint32_t i = prefix; i < r_planes.size(); i++) {
				if (r_planes[i].is_equal_approx_any_side(p_plane)) {
					match = i;
					break;
				}
			}
		} else {
			for (int sign = 0; sign < 2; sign++) {
				const Vector3i center = key(sign == 0 ? p_plane : -p_plane);
				for (int x = -1; x <= 1; x++) {
					for (int y = -1; y <= 1; y++) {
						for (int z = -1; z <= 1; z++) {
							const LocalVector<uint32_t> *candidates = buckets.getptr(center + Vector3i(x, y, z));
							if (!candidates) {
								continue;
							}
							for (uint32_t index : *candidates) {
								if (index < match && r_planes[index].is_equal_approx_any_side(p_plane)) {
									match = index;
								}
							}
						}
					}
				}
			}
		}
		if (match != UINT32_MAX) {
			return match;
		}
		const uint32_t index = r_planes.size();
		r_planes.push_back(p_plane);
		if (p_plane.is_finite()) {
			buckets[key(p_plane)].push_back(index);
		}
		return index;
	}
};
} // namespace

void LightmapGIData::add_user(const NodePath &p_path, const Rect2 &p_uv_scale, int p_slice_index, int32_t p_sub_instance) {
	User user;
	user.path = p_path;
	user.uv_scale = p_uv_scale;
	user.slice_index = p_slice_index;
	user.sub_instance = p_sub_instance;
	users.push_back(user);
}

int LightmapGIData::get_user_count() const {
	return users.size();
}

NodePath LightmapGIData::get_user_path(int p_user) const {
	ERR_FAIL_INDEX_V(p_user, users.size(), NodePath());
	return users[p_user].path;
}

int32_t LightmapGIData::get_user_sub_instance(int p_user) const {
	ERR_FAIL_INDEX_V(p_user, users.size(), -1);
	return users[p_user].sub_instance;
}

Rect2 LightmapGIData::get_user_lightmap_uv_scale(int p_user) const {
	ERR_FAIL_INDEX_V(p_user, users.size(), Rect2());
	return users[p_user].uv_scale;
}

int LightmapGIData::get_user_lightmap_slice_index(int p_user) const {
	ERR_FAIL_INDEX_V(p_user, users.size(), -1);
	return users[p_user].slice_index;
}

void LightmapGIData::clear_users() {
	users.clear();
}

void LightmapGIData::_set_user_data(const Array &p_data) {
	ERR_FAIL_COND((p_data.size() % 4) != 0);
	users.clear();
	for (int i = 0; i < p_data.size(); i += 4) {
		add_user(p_data[i + 0], p_data[i + 1], p_data[i + 2], p_data[i + 3]);
	}
}

Array LightmapGIData::_get_user_data() const {
	Array ret;
	for (int i = 0; i < users.size(); i++) {
		ret.push_back(users[i].path);
		ret.push_back(users[i].uv_scale);
		ret.push_back(users[i].slice_index);
		ret.push_back(users[i].sub_instance);
	}
	return ret;
}

void LightmapGIData::set_lightmap_textures(const TypedArray<TextureLayered> &p_data) {
	storage_light_textures = p_data;
	if (p_data.is_empty()) {
		combined_light_texture = Ref<TextureLayered>();
		_reset_lightmap_textures();
		return;
	}

	if (p_data.size() == 1) {
		combined_light_texture = p_data[0];
	} else {
		Vector<Ref<Image>> images;
		for (int i = 0; i < p_data.size(); i++) {
			Ref<TextureLayered> texture = p_data[i];
			ERR_FAIL_COND_MSG(texture.is_null(), vformat("Invalid TextureLayered at index %d.", i));
			for (int j = 0; j < texture->get_layers(); j++) {
				images.push_back(texture->get_layer_data(j));
			}
		}

		Ref<Texture2DArray> combined_texture;
		combined_texture.instantiate();

		combined_texture->create_from_images(images);
		combined_light_texture = combined_texture;
	}
	_reset_lightmap_textures();
}

TypedArray<TextureLayered> LightmapGIData::get_lightmap_textures() const {
	return storage_light_textures;
}

void LightmapGIData::set_shadowmask_textures(const TypedArray<TextureLayered> &p_data) {
	storage_shadowmask_textures = p_data;

	if (p_data.is_empty()) {
		combined_shadowmask_texture = Ref<TextureLayered>();
		_reset_shadowmask_textures();
		return;
	}

	if (p_data.size() == 1) {
		combined_shadowmask_texture = p_data[0];

	} else {
		Vector<Ref<Image>> images;
		for (int i = 0; i < p_data.size(); i++) {
			Ref<TextureLayered> texture = p_data[i];
			ERR_FAIL_COND_MSG(texture.is_null(), vformat("Invalid TextureLayered at index %d.", i));
			for (int j = 0; j < texture->get_layers(); j++) {
				images.push_back(texture->get_layer_data(j));
			}
		}

		Ref<Texture2DArray> combined_texture;
		combined_texture.instantiate();

		combined_texture->create_from_images(images);
		combined_shadowmask_texture = combined_texture;
	}

	_reset_shadowmask_textures();
}

TypedArray<TextureLayered> LightmapGIData::get_shadowmask_textures() const {
	return storage_shadowmask_textures;
}

void LightmapGIData::clear_shadowmask_textures() {
	RS::get_singleton()->lightmap_set_shadowmask_textures(lightmap, RID());
	storage_shadowmask_textures.clear();
	combined_shadowmask_texture.unref();
}

bool LightmapGIData::has_shadowmask_textures() {
	return !storage_shadowmask_textures.is_empty() && combined_shadowmask_texture.is_valid();
}

RID LightmapGIData::get_rid() const {
	return lightmap;
}

void LightmapGIData::clear() {
	users.clear();
}

void LightmapGIData::_reset_lightmap_textures() {
	RS::get_singleton()->lightmap_set_textures(lightmap, combined_light_texture.is_valid() ? combined_light_texture->get_rid() : RID(), uses_spherical_harmonics);
}

void LightmapGIData::_reset_shadowmask_textures() {
	RS::get_singleton()->lightmap_set_shadowmask_textures(lightmap, combined_shadowmask_texture.is_valid() ? combined_shadowmask_texture->get_rid() : RID());
}

void LightmapGIData::set_uses_spherical_harmonics(bool p_enable) {
	uses_spherical_harmonics = p_enable;
	_reset_lightmap_textures();
}

bool LightmapGIData::is_using_spherical_harmonics() const {
	return uses_spherical_harmonics;
}

void LightmapGIData::_set_uses_packed_directional(bool p_enable) {
	_uses_packed_directional = p_enable;
}

bool LightmapGIData::_is_using_packed_directional() const {
	return _uses_packed_directional;
}

void LightmapGIData::update_shadowmask_mode(ShadowmaskMode p_mode) {
	RS::get_singleton()->lightmap_set_shadowmask_mode(lightmap, (RSE::ShadowmaskMode)p_mode);
}

LightmapGIData::ShadowmaskMode LightmapGIData::get_shadowmask_mode() const {
	return (ShadowmaskMode)RS::get_singleton()->lightmap_get_shadowmask_mode(lightmap);
}

void LightmapGIData::update_specular_intensity(float p_intensity) {
	RS::get_singleton()->lightmap_set_specular_intensity(lightmap, p_intensity);
}

void LightmapGIData::set_capture_data(const AABB &p_bounds, bool p_interior, const PackedVector3Array &p_points, const PackedColorArray &p_point_sh, const PackedInt32Array &p_tetrahedra, const PackedInt32Array &p_bsp_tree, float p_baked_exposure, uint32_t p_lightprobe_hash) {
	if (p_points.size()) {
		int pc = p_points.size();
		ERR_FAIL_COND(pc * 9 != p_point_sh.size());
		ERR_FAIL_COND((p_tetrahedra.size() % 4) != 0);
		ERR_FAIL_COND((p_bsp_tree.size() % 6) != 0);
		RS::get_singleton()->lightmap_set_probe_capture_data(lightmap, p_points, p_point_sh, p_tetrahedra, p_bsp_tree);
		RS::get_singleton()->lightmap_set_probe_bounds(lightmap, p_bounds);
		RS::get_singleton()->lightmap_set_probe_interior(lightmap, p_interior);
	} else {
		RS::get_singleton()->lightmap_set_probe_capture_data(lightmap, PackedVector3Array(), PackedColorArray(), PackedInt32Array(), PackedInt32Array());
		RS::get_singleton()->lightmap_set_probe_bounds(lightmap, AABB());
		RS::get_singleton()->lightmap_set_probe_interior(lightmap, false);
	}
	RS::get_singleton()->lightmap_set_baked_exposure_normalization(lightmap, p_baked_exposure);
	baked_exposure = p_baked_exposure;
	lightprobe_hash = p_lightprobe_hash;
	interior = p_interior;
	bounds = p_bounds;
}

PackedVector3Array LightmapGIData::get_capture_points() const {
	return RS::get_singleton()->lightmap_get_probe_capture_points(lightmap);
}

PackedColorArray LightmapGIData::get_capture_sh() const {
	return RS::get_singleton()->lightmap_get_probe_capture_sh(lightmap);
}

PackedInt32Array LightmapGIData::get_capture_tetrahedra() const {
	return RS::get_singleton()->lightmap_get_probe_capture_tetrahedra(lightmap);
}

PackedInt32Array LightmapGIData::get_capture_bsp_tree() const {
	return RS::get_singleton()->lightmap_get_probe_capture_bsp_tree(lightmap);
}

uint32_t LightmapGIData::get_lightprobe_hash() const {
	return lightprobe_hash;
}

AABB LightmapGIData::get_capture_bounds() const {
	return bounds;
}

bool LightmapGIData::is_interior() const {
	return interior;
}

float LightmapGIData::get_baked_exposure() const {
	return baked_exposure;
}

void LightmapGIData::_set_probe_data(const Dictionary &p_data) {
	ERR_FAIL_COND(!p_data.has("bounds"));
	ERR_FAIL_COND(!p_data.has("points"));
	ERR_FAIL_COND(!p_data.has("tetrahedra"));
	ERR_FAIL_COND(!p_data.has("bsp"));
	ERR_FAIL_COND(!p_data.has("sh"));
	ERR_FAIL_COND(!p_data.has("interior"));
	ERR_FAIL_COND(!p_data.has("baked_exposure"));

	uint32_t phash = 0;
	if (p_data.has("lightprobe_hash")) { // Older versions will not have it.
		phash = p_data["lightprobe_hash"];
	}
	set_capture_data(p_data["bounds"], p_data["interior"], p_data["points"], p_data["sh"], p_data["tetrahedra"], p_data["bsp"], p_data["baked_exposure"], phash);
}

Dictionary LightmapGIData::_get_probe_data() const {
	Dictionary d;
	d["bounds"] = get_capture_bounds();
	d["points"] = get_capture_points();
	d["tetrahedra"] = get_capture_tetrahedra();
	d["bsp"] = get_capture_bsp_tree();
	d["sh"] = get_capture_sh();
	d["interior"] = is_interior();
	d["baked_exposure"] = get_baked_exposure();
	d["lightprobe_hash"] = lightprobe_hash;
	return d;
}

#ifndef DISABLE_DEPRECATED
void LightmapGIData::set_light_texture(const Ref<TextureLayered> &p_light_texture) {
	TypedArray<TextureLayered> arr = { p_light_texture };
	set_lightmap_textures(arr);
}

Ref<TextureLayered> LightmapGIData::get_light_texture() const {
	if (storage_light_textures.is_empty()) {
		return Ref<TextureLayered>();
	}
	return storage_light_textures.get(0);
}

void LightmapGIData::_set_light_textures_data(const Array &p_data) {
	set_lightmap_textures(p_data);
}

Array LightmapGIData::_get_light_textures_data() const {
	return Array(storage_light_textures);
}
#endif

void LightmapGIData::_bind_methods() {
	ClassDB::bind_method(D_METHOD("_set_user_data", "data"), &LightmapGIData::_set_user_data);
	ClassDB::bind_method(D_METHOD("_get_user_data"), &LightmapGIData::_get_user_data);

	ClassDB::bind_method(D_METHOD("set_lightmap_textures", "light_textures"), &LightmapGIData::set_lightmap_textures);
	ClassDB::bind_method(D_METHOD("get_lightmap_textures"), &LightmapGIData::get_lightmap_textures);

	ClassDB::bind_method(D_METHOD("set_shadowmask_textures", "shadowmask_textures"), &LightmapGIData::set_shadowmask_textures);
	ClassDB::bind_method(D_METHOD("get_shadowmask_textures"), &LightmapGIData::get_shadowmask_textures);

	ClassDB::bind_method(D_METHOD("set_uses_spherical_harmonics", "uses_spherical_harmonics"), &LightmapGIData::set_uses_spherical_harmonics);
	ClassDB::bind_method(D_METHOD("is_using_spherical_harmonics"), &LightmapGIData::is_using_spherical_harmonics);

	ClassDB::bind_method(D_METHOD("_set_uses_packed_directional", "_uses_packed_directional"), &LightmapGIData::_set_uses_packed_directional);
	ClassDB::bind_method(D_METHOD("_is_using_packed_directional"), &LightmapGIData::_is_using_packed_directional);

	ClassDB::bind_method(D_METHOD("add_user", "path", "uv_scale", "slice_index", "sub_instance"), &LightmapGIData::add_user);
	ClassDB::bind_method(D_METHOD("get_user_count"), &LightmapGIData::get_user_count);
	ClassDB::bind_method(D_METHOD("get_user_path", "user_idx"), &LightmapGIData::get_user_path);
	ClassDB::bind_method(D_METHOD("clear_users"), &LightmapGIData::clear_users);

	ClassDB::bind_method(D_METHOD("_set_probe_data", "data"), &LightmapGIData::_set_probe_data);
	ClassDB::bind_method(D_METHOD("_get_probe_data"), &LightmapGIData::_get_probe_data);

	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "lightmap_textures", PROPERTY_HINT_ARRAY_TYPE, "TextureLayered", PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY), "set_lightmap_textures", "get_lightmap_textures");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "shadowmask_textures", PROPERTY_HINT_ARRAY_TYPE, "TextureLayered", PROPERTY_USAGE_DEFAULT | PROPERTY_USAGE_READ_ONLY), "set_shadowmask_textures", "get_shadowmask_textures");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "uses_spherical_harmonics", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR | PROPERTY_USAGE_INTERNAL), "set_uses_spherical_harmonics", "is_using_spherical_harmonics");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "user_data", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR | PROPERTY_USAGE_INTERNAL), "_set_user_data", "_get_user_data");
	ADD_PROPERTY(PropertyInfo(Variant::DICTIONARY, "probe_data", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR | PROPERTY_USAGE_INTERNAL), "_set_probe_data", "_get_probe_data");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "_uses_packed_directional", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NO_EDITOR | PROPERTY_USAGE_INTERNAL), "_set_uses_packed_directional", "_is_using_packed_directional");

#ifndef DISABLE_DEPRECATED
	ClassDB::bind_method(D_METHOD("set_light_texture", "light_texture"), &LightmapGIData::set_light_texture);
	ClassDB::bind_method(D_METHOD("get_light_texture"), &LightmapGIData::get_light_texture);

	ClassDB::bind_method(D_METHOD("_set_light_textures_data", "data"), &LightmapGIData::_set_light_textures_data);
	ClassDB::bind_method(D_METHOD("_get_light_textures_data"), &LightmapGIData::_get_light_textures_data);

	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "light_texture", PROPERTY_HINT_RESOURCE_TYPE, TextureLayered::get_class_static(), PROPERTY_USAGE_NONE), "set_light_texture", "get_light_texture");
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "light_textures", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_INTERNAL), "_set_light_textures_data", "_get_light_textures_data");
#endif

	BIND_ENUM_CONSTANT(SHADOWMASK_MODE_NONE);
	BIND_ENUM_CONSTANT(SHADOWMASK_MODE_REPLACE);
	BIND_ENUM_CONSTANT(SHADOWMASK_MODE_OVERLAY);
}

LightmapGIData::LightmapGIData() {
	lightmap = RS::get_singleton()->lightmap_create();
}

LightmapGIData::~LightmapGIData() {
	ERR_FAIL_NULL(RenderingServer::get_singleton());
	RS::get_singleton()->free_rid(lightmap);
}

///////////////////////////

void LightmapGI::_find_meshes_and_lights(Node *p_at_node, Vector<MeshesFound> &meshes, Vector<LightsFound> &lights, Vector<Vector3> &probes) {
	MeshInstance3D *mi = Object::cast_to<MeshInstance3D>(p_at_node);
	if (mi && mi->get_gi_mode() == GeometryInstance3D::GI_MODE_STATIC && mi->is_visible_in_tree()) {
		Ref<Mesh> mesh = mi->get_mesh();
		if (mesh.is_valid()) {
			bool all_have_uv2_and_normal = true;
			bool surfaces_found = false;
			for (int i = 0; i < mesh->get_surface_count(); i++) {
				if (mesh->surface_get_primitive_type(i) != Mesh::PRIMITIVE_TRIANGLES) {
					continue;
				}
				if (!(mesh->surface_get_format(i) & Mesh::ARRAY_FORMAT_TEX_UV2)) {
					all_have_uv2_and_normal = false;
					break;
				}
				if (!(mesh->surface_get_format(i) & Mesh::ARRAY_FORMAT_NORMAL)) {
					all_have_uv2_and_normal = false;
					break;
				}
				surfaces_found = true;
			}

			if (surfaces_found && all_have_uv2_and_normal) {
				//READY TO BAKE! size hint could be computed if not found, actually..

				MeshesFound mf;
				mf.xform = get_global_transform().affine_inverse() * mi->get_global_transform();
				mf.node_path = get_path_to(mi);
				mf.subindex = -1;
				mf.mesh = mesh;
				mf.lightmap_scale = mi->get_lightmap_texel_scale();

				Ref<Material> all_override = mi->get_material_override();
				for (int i = 0; i < mesh->get_surface_count(); i++) {
					if (all_override.is_valid()) {
						mf.overrides.push_back(all_override);
					} else {
						mf.overrides.push_back(mi->get_surface_override_material(i));
					}
				}

				meshes.push_back(mf);
			}
		}
	}

	Node3D *s = Object::cast_to<Node3D>(p_at_node);

	if (!mi && s) {
		Array bmeshes = p_at_node->call("get_bake_meshes");
		if (bmeshes.size() && (bmeshes.size() & 1) == 0) {
			Transform3D xf = get_global_transform().affine_inverse() * s->get_global_transform();
			for (int i = 0; i < bmeshes.size(); i += 2) {
				Ref<Mesh> mesh = bmeshes[i];
				if (mesh.is_null()) {
					continue;
				}

				MeshesFound mf;

				Transform3D mesh_xf = bmeshes[i + 1];
				mf.xform = xf * mesh_xf;
				mf.node_path = get_path_to(s);
				mf.subindex = i / 2;
				mf.lightmap_scale = 1.0;
				mf.mesh = mesh;

				meshes.push_back(mf);
			}
		}
	}

	Light3D *light = Object::cast_to<Light3D>(p_at_node);

	if (light && light->get_bake_mode() != Light3D::BAKE_DISABLED) {
		LightsFound lf;
		lf.xform = get_global_transform().affine_inverse() * light->get_global_transform();
		lf.light = light;
		lights.push_back(lf);
	}

	LightmapProbe *probe = Object::cast_to<LightmapProbe>(p_at_node);

	if (probe) {
		Transform3D xf = get_global_transform().affine_inverse() * probe->get_global_transform();
		probes.push_back(xf.origin);
	}

	for (int i = 0; i < p_at_node->get_child_count(); i++) {
		Node *child = p_at_node->get_child(i);
		if (!child->get_owner()) {
			continue; //maybe a helper
		}

		_find_meshes_and_lights(child, meshes, lights, probes);
	}
}

int LightmapGI::_bsp_get_simplex_side(const LocalVector<Vector3> &p_points, const LocalVector<BSPSimplex> &p_simplices, const Plane &p_plane, uint32_t p_simplex, BSPPointCache &r_point_cache) const {
	int over = 0;
	int under = 0;
	const BSPSimplex &s = p_simplices[p_simplex];
	for (int i = 0; i < 4; i++) {
		const uint32_t point = s.vertices[i];
		if (r_point_cache.versions[point] != r_point_cache.version) {
			const Vector3 v = p_points[point];
			// Preserve the original tolerance and above-plane comparison exactly.
			const int8_t side = p_plane.has_point(v, 1.0 / (1 << 13)) ? 0 : (p_plane.is_point_over(v) ? 1 : -1);
			r_point_cache.sides[point] = side;
			r_point_cache.versions[point] = r_point_cache.version;
		}
		const int8_t side = r_point_cache.sides[point];
		over += side > 0;
		under += side < 0;
	}

	ERR_FAIL_COND_V(under == 0 && over == 0, -2); //should never happen, we discarded flat simplices before, but in any case drop it from the bsp tree and throw an error
	if (under == 0) {
		return 1; // all over
	} else if (over == 0) {
		return -1; // all under
	} else {
		return 0; // crossing
	}
}

//#define DEBUG_BSP

int32_t LightmapGI::_compute_bsp_tree(const LocalVector<Vector3> &p_points, LocalVector<int32_t> &planes_tested, const LocalVector<BSPSimplex> &p_simplices, const LocalVector<int32_t> &p_simplex_indices, LocalVector<BSPNode> &bsp_nodes, const LocalVector<BSPFace> &p_faces, BSPPointCache &r_point_cache) {
	ERR_FAIL_COND_V(p_simplex_indices.size() < 2, -1);

	int32_t node_index = (int32_t)bsp_nodes.size();
	bsp_nodes.push_back(BSPNode());

	//test with all the simplex planes
	Plane best_plane;
	float best_plane_score = -1.0;

	// Adjacent pairs have an exact topological separating-face candidate. Verify
	// both sides with the original tolerance before taking this leaf shortcut.
	if (p_simplex_indices.size() == 2) {
		const BSPSimplex &simplex = p_simplices[p_simplex_indices[0]];
		for (int j = 0; j < 4; j++) {
			const BSPFace &face = p_faces[simplex.faces[j]];
			if (!face.manifold || !((face.simplices[0] == p_simplex_indices[0] && face.simplices[1] == p_simplex_indices[1]) || (face.simplices[1] == p_simplex_indices[0] && face.simplices[0] == p_simplex_indices[1]))) {
				continue;
			}
			r_point_cache.begin_plane();
			const Plane &plane = simplex.face_planes[j];
			const int side0 = _bsp_get_simplex_side(p_points, p_simplices, plane, p_simplex_indices[0], r_point_cache);
			const int side1 = _bsp_get_simplex_side(p_points, p_simplices, plane, p_simplex_indices[1], r_point_cache);
			if ((side0 == -1 && side1 == 1) || (side0 == 1 && side1 == -1)) {
				best_plane = plane;
				best_plane_score = 1.0;
				break;
			}
		}
	}

	for (const int idx : p_simplex_indices) {
		if (best_plane_score == 1.0f) {
			break; // A perfect balanced split cannot be improved.
		}
		const BSPSimplex &s = p_simplices[idx];
		for (int j = 0; j < 4 && best_plane_score < 1.0f; j++) {
			uint32_t plane_index = s.planes[j];
			if (planes_tested[plane_index] == node_index) {
				continue; //tested this plane already
			}

			planes_tested[plane_index] = node_index;

			// Cached in this face's original vertex order, not its deduplicated
			// representative plane, to preserve precision at large coordinates.
			const Plane &plane = s.face_planes[j];
			r_point_cache.begin_plane();

			//test with all the simplices
			int over_count = 0;
			int under_count = 0;

			for (const int &index : p_simplex_indices) {
				int side = _bsp_get_simplex_side(p_points, p_simplices, plane, index, r_point_cache);
				if (side == -2) {
					continue; //this simplex is invalid, skip for now
				} else if (side < 0) {
					under_count++;
				} else if (side > 0) {
					over_count++;
				}
			}

			if (under_count == 0 && over_count == 0) {
				continue; //most likely precision issue with a flat simplex, do not try this plane
			}

			if (under_count > over_count) { //make sure under is always less than over, so we can compute the same ratio
				SWAP(under_count, over_count);
			}

			float score = 0; //by default, score is 0 (worst)
			if (over_count > 0) {
				// Simplices that are intersected by the plane are moved into both the over
				// and under subtrees which makes the entire tree deeper, so the best plane
				// will have the least intersections while separating the simplices evenly.
				float balance = float(under_count) / over_count;
				float separation = float(over_count + under_count) / p_simplex_indices.size();
				score = balance * separation * separation;
			}

			if (score > best_plane_score) {
				best_plane = plane;
				best_plane_score = score;
			}
		}
	}

	// We often end up with two (or on rare occasions, three) simplices that are
	// either disjoint or share one vertex and don't have a separating plane
	// among their faces. The fallback is to loop through new planes created
	// with one vertex of the first simplex and two vertices of the second until
	// we find a winner.
	if (best_plane_score == 0) {
		const BSPSimplex &simplex0 = p_simplices[p_simplex_indices[0]];
		const BSPSimplex &simplex1 = p_simplices[p_simplex_indices[1]];

		for (uint32_t i = 0; i < 4 && !best_plane_score; i++) {
			Vector3 v0 = p_points[simplex0.vertices[i]];
			for (uint32_t j = 0; j < 3 && !best_plane_score; j++) {
				if (simplex0.vertices[i] == simplex1.vertices[j]) {
					break;
				}
				Vector3 v1 = p_points[simplex1.vertices[j]];
				for (uint32_t k = j + 1; k < 4; k++) {
					if (simplex0.vertices[i] == simplex1.vertices[k]) {
						break;
					}
					Vector3 v2 = p_points[simplex1.vertices[k]];

					Plane plane = Plane(v0, v1, v2);
					if (plane == Plane()) { // When v0, v1, and v2 are collinear, they can't form a plane.
						continue;
					}
					r_point_cache.begin_plane();
					int32_t side0 = _bsp_get_simplex_side(p_points, p_simplices, plane, p_simplex_indices[0], r_point_cache);
					int32_t side1 = _bsp_get_simplex_side(p_points, p_simplices, plane, p_simplex_indices[1], r_point_cache);
					if ((side0 == 1 && side1 == -1) || (side0 == -1 && side1 == 1)) {
						best_plane = plane;
						best_plane_score = 1.0;
						break;
					}
				}
			}
		}
	}

	LocalVector<int32_t> indices_over;
	LocalVector<int32_t> indices_under;

	r_point_cache.begin_plane();
	//split again, but add to list
	for (const uint32_t index : p_simplex_indices) {
		int side = _bsp_get_simplex_side(p_points, p_simplices, best_plane, index, r_point_cache);

		if (side == -2) {
			continue; //simplex sits on the plane, does not make sense to use it
		}
		if (side <= 0) {
			indices_under.push_back(index);
		}

		if (side >= 0) {
			indices_over.push_back(index);
		}
	}

#ifdef DEBUG_BSP
	print_line("node " + itos(node_index) + " found plane: " + best_plane + " score:" + rtos(best_plane_score) + " - over " + itos(indices_over.size()) + " under " + itos(indices_under.size()));
#endif

	if (best_plane_score < 0.0 || indices_over.size() == p_simplex_indices.size() || indices_under.size() == p_simplex_indices.size()) {
		// Failed to separate the tetrahedrons using planes
		// this means Delaunay broke at some point.
		// Luckily, because we are using tetrahedrons, we can resort to
		// less precise but still working ways to generate the separating plane
		// this will most likely look bad when interpolating, but at least it will not crash.
		// and the artifact will most likely also be very small, so too difficult to notice.

		//find the longest axis

		WARN_PRINT("Inconsistency found in triangulation while building BSP, probe interpolation quality may degrade a bit.");

		LocalVector<Vector3> centers;
		AABB bounds_all;
		for (uint32_t i = 0; i < p_simplex_indices.size(); i++) {
			AABB bounds;
			for (uint32_t j = 0; j < 4; j++) {
				Vector3 p = p_points[p_simplices[p_simplex_indices[i]].vertices[j]];
				if (j == 0) {
					bounds.position = p;
				} else {
					bounds.expand_to(p);
				}
			}
			centers.push_back(bounds.get_center());
			if (i == 0) {
				bounds_all = bounds;
			} else {
				bounds_all.merge_with(bounds);
			}
		}
		Vector3::Axis longest_axis = Vector3::Axis(bounds_all.get_longest_axis_index());

		//find the simplex that will go under
		uint32_t min_d_idx = 0;
		real_t min_d_dist = centers[0][longest_axis];

		for (uint32_t i = 0; i < centers.size(); i++) {
			if (centers[i][longest_axis] < min_d_dist) {
				min_d_idx = i;
				min_d_dist = centers[i][longest_axis];
			}
		}
		//rebuild best_plane and over/under arrays
		best_plane = Plane();
		best_plane.normal[longest_axis] = 1.0;
		best_plane.d = min_d_dist;

		indices_under.clear();
		indices_under.push_back(p_simplex_indices[min_d_idx]);

		indices_over.clear();

		for (uint32_t i = 0; i < p_simplex_indices.size(); i++) {
			if (i == min_d_idx) {
				continue;
			}
			indices_over.push_back(p_simplex_indices[i]);
		}
	}

	BSPNode node;
	node.plane = best_plane;

	if (indices_under.is_empty()) {
		//nothing to do here
		node.under = BSPNode::EMPTY_LEAF;
	} else if (indices_under.size() == 1) {
		node.under = -(indices_under[0] + 1);
	} else {
		node.under = _compute_bsp_tree(p_points, planes_tested, p_simplices, indices_under, bsp_nodes, p_faces, r_point_cache);
	}

	if (indices_over.is_empty()) {
		//nothing to do here
		node.over = BSPNode::EMPTY_LEAF;
	} else if (indices_over.size() == 1) {
		node.over = -(indices_over[0] + 1);
	} else {
		node.over = _compute_bsp_tree(p_points, planes_tested, p_simplices, indices_over, bsp_nodes, p_faces, r_point_cache);
	}

	bsp_nodes[node_index] = node;

	return node_index;
}

bool LightmapGI::_lightmap_bake_step_function(float p_completion, const String &p_text, void *ud, bool p_refresh) {
	BakeStepUD *bsud = (BakeStepUD *)ud;
	bool ret = false;
	if (bsud->func) {
		ret = bsud->func(bsud->from_percent + p_completion * (bsud->to_percent - bsud->from_percent), p_text, bsud->ud, p_refresh);
	}
	return ret;
}

void LightmapGI::_plot_triangle_into_octree(GenProbesOctree *p_cell, float p_cell_size, const Vector3 *p_triangle) {
	for (int i = 0; i < 8; i++) {
		Vector3i pos = p_cell->offset;
		uint32_t half_size = p_cell->size / 2;
		if (i & 1) {
			pos.x += half_size;
		}
		if (i & 2) {
			pos.y += half_size;
		}
		if (i & 4) {
			pos.z += half_size;
		}

		AABB subcell;
		subcell.position = Vector3(pos) * p_cell_size;
		subcell.size = Vector3(half_size, half_size, half_size) * p_cell_size;

		if (!Geometry3D::triangle_box_overlap(subcell.get_center(), subcell.size * 0.5, p_triangle)) {
			continue;
		}

		if (p_cell->children[i] == nullptr) {
			GenProbesOctree *child = memnew(GenProbesOctree);
			child->offset = pos;
			child->size = half_size;
			p_cell->children[i] = child;
		}

		if (half_size > 1) {
			//still levels missing
			_plot_triangle_into_octree(p_cell->children[i], p_cell_size, p_triangle);
		}
	}
}

void LightmapGI::_gen_new_positions_from_octree(const GenProbesOctree *p_cell, float p_cell_size, const Vector<Vector3> &probe_positions, LocalVector<Vector3> &new_probe_positions, HashMap<Vector3i, bool> &positions_used, const AABB &p_bounds) {
	for (int i = 0; i < 8; i++) {
		Vector3i pos = p_cell->offset;
		if (i & 1) {
			pos.x += p_cell->size;
		}
		if (i & 2) {
			pos.y += p_cell->size;
		}
		if (i & 4) {
			pos.z += p_cell->size;
		}

		if (p_cell->size == 1 && !positions_used.has(pos)) {
			//new position to insert!
			Vector3 real_pos = p_bounds.position + Vector3(pos) * p_cell_size;
			//see if a user submitted probe is too close
			int ppcount = probe_positions.size();
			const Vector3 *pp = probe_positions.ptr();
			bool exists = false;
			for (int j = 0; j < ppcount; j++) {
				if (pp[j].distance_to(real_pos) < (p_cell_size * 0.5f)) {
					exists = true;
					break;
				}
			}

			if (!exists) {
				new_probe_positions.push_back(real_pos);
			}

			positions_used[pos] = true;
		}

		if (p_cell->children[i] != nullptr) {
			_gen_new_positions_from_octree(p_cell->children[i], p_cell_size, probe_positions, new_probe_positions, positions_used, p_bounds);
		}
	}
}

LightmapGI::BakeError LightmapGI::_save_and_reimport_atlas_textures(const Ref<Lightmapper> p_lightmapper, const String &p_base_name, TypedArray<TextureLayered> &r_textures, bool p_is_shadowmask) const {
	Vector<Ref<Image>> images;
	images.resize(p_is_shadowmask ? p_lightmapper->get_shadowmask_texture_count() : p_lightmapper->get_bake_texture_count());

	for (int i = 0; i < images.size(); i++) {
		images.set(i, p_is_shadowmask ? p_lightmapper->get_shadowmask_texture(i) : p_lightmapper->get_bake_texture(i));
	}

	const int slice_count = images.size();
	const int slice_width = images[0]->get_width();
	const int slice_height = images[0]->get_height();
	const int slice_pixels = slice_width * slice_height;

	// Stacked slices must fit both the image dimension and total pixel limits.
	const int slices_per_texture = MIN(Image::MAX_HEIGHT / slice_height, Image::MAX_PIXELS / slice_pixels);
	ERR_FAIL_COND_V(slices_per_texture == 0, LightmapGI::BAKE_ERROR_CANT_CREATE_IMAGE);
	const int texture_count = Math::ceil(slice_count / (float)slices_per_texture);
	const int last_count = slice_count % slices_per_texture;

	r_textures.resize(texture_count);

	for (int i = 0; i < texture_count; i++) {
		const int texture_slice_count = (i == texture_count - 1 && last_count != 0) ? last_count : slices_per_texture;

		Ref<Image> texture_image = Image::create_empty(slice_width, slice_height * texture_slice_count, false, images[0]->get_format());

		for (int j = 0; j < texture_slice_count; j++) {
			texture_image->blit_rect(images[i * slices_per_texture + j], Rect2i(0, 0, slice_width, slice_height), Point2i(0, slice_height * j));
		}

		const String atlas_path = (texture_count > 1 ? p_base_name + "_" + itos(i) : p_base_name) + (p_is_shadowmask ? ".png" : ".exr");
		const String config_path = atlas_path + ".import";

		Ref<ConfigFile> config;
		config.instantiate();

		// Load an import configuration if present.
		if (FileAccess::exists(config_path)) {
			config->load(config_path);
		}

		config->set_value("remap", "importer", "2d_array_texture");
		config->set_value("remap", "type", "CompressedTexture2DArray");
		if (!config->has_section_key("params", "compress/mode")) {
			// Do not override an existing compression mode.
			config->set_value("params", "compress/mode", 2);
		}
		config->set_value("params", "compress/channel_pack", 1);
		config->set_value("params", "mipmaps/generate", false);
		config->set_value("params", "slices/horizontal", 1);
		config->set_value("params", "slices/vertical", texture_slice_count);

		config->save(config_path);

		if (supersampling_enabled) {
			texture_image->resize(texture_image->get_width() / supersampling_factor, texture_image->get_height() / supersampling_factor, Image::INTERPOLATE_TRILINEAR);
		}

		// Save the file.
		Error save_err;
		if (p_is_shadowmask) {
			save_err = texture_image->save_png(atlas_path);
		} else {
			save_err = texture_image->save_exr(atlas_path, false);
		}

		ERR_FAIL_COND_V(save_err, LightmapGI::BAKE_ERROR_CANT_CREATE_IMAGE);

		// Reimport the file.
		ResourceLoader::import(atlas_path);
		Ref<TextureLayered> t = ResourceLoader::load(atlas_path); // If already loaded, it will be updated on refocus?
		ERR_FAIL_COND_V(t.is_null(), LightmapGI::BAKE_ERROR_CANT_CREATE_IMAGE);

		// Store the atlas in the array.
		r_textures[i] = t;
	}

	return LightmapGI::BAKE_ERROR_OK;
}

void LightmapGI::_build_area_light_texture_atlas(const Vector<LightmapGI::LightsFound> &lights_found, HashMap<Ref<Texture2D>, AreaLightAtlasTexture> &r_textures, Size2i &r_atlas_size, int &r_mipmaps) const {
	if (RenderingServer::get_singleton()->get_current_rendering_method() != "gl_compatibility") { // area light textures unsupported in compat
		r_mipmaps = 8;
		r_atlas_size = Size2i(pow(2, r_mipmaps), pow(2, r_mipmaps));

		for (int i = 0; i < lights_found.size(); i++) {
			Light3D *light = lights_found[i].light;
			if (Object::cast_to<AreaLight3D>(light)) {
				AreaLight3D *l = Object::cast_to<AreaLight3D>(light);
				if (l->get_area_texture().is_valid() && !r_textures.has(l->get_area_texture())) {
					r_textures[l->get_area_texture()] = AreaLightAtlasTexture();
				}
			} else if (light->get_bake_mode() == Light3D::BAKE_STATIC && light->get_projector().is_valid() && !r_textures.has(light->get_projector())) {
				r_textures[light->get_projector()] = AreaLightAtlasTexture();
			}
		}
	}

	if (r_textures.size() == 0) {
		r_mipmaps = 1;
		r_atlas_size = Size2i(1, 1);
		return;
	}

	struct SortItem {
		Ref<Texture2D> texture;
		Size2i pixel_size;
		Size2i size;
		Point2i pos;

		bool operator<(const SortItem &p_item) const {
			//sort larger to smaller
			if (size.height == p_item.size.height) {
				return size.width > p_item.size.width;
			} else {
				return size.height > p_item.size.height;
			}
		}
	};

	//generate atlas
	Vector<SortItem> itemsv;
	itemsv.resize(r_textures.size());
	uint32_t base_size = 1;

	int idx = 0;
	int border = 1 << (r_mipmaps - 1);

	for (const KeyValue<Ref<Texture2D>, AreaLightAtlasTexture> &E : r_textures) {
		Ref<Texture2D> tex = E.key;
		Size2i tex_size = Size2i(tex->get_width(), tex->get_height());

		SortItem &si = itemsv.write[idx];

		Vector2i b_size = Vector2i(Math::ceil(float(tex_size.width) / border), Math::ceil(float(tex_size.height) / border));
		si.size.width = b_size.width + 1;
		si.size.height = b_size.height + 1;
		si.pixel_size = b_size * border; // components are either small powers of 2 or N * border
		if (tex_size.width < border) {
			si.pixel_size.width = Math::nearest_power_of_2_templated(tex_size.width);
		}
		if (tex_size.height < border) {
			si.pixel_size.height = Math::nearest_power_of_2_templated(tex_size.height);
		}

		if (base_size < (uint32_t)si.size.width) {
			base_size = Math::nearest_power_of_2_templated(si.size.width);
		}

		si.texture = tex;
		idx++;
	}

	//sort items by size
	itemsv.sort();

	//attempt to create atlas
	int item_count = itemsv.size();
	SortItem *items = itemsv.ptrw();

	int atlas_height = 0;

	while (true) {
		Vector<int> v_offsetsv;
		v_offsetsv.resize(base_size);

		int *v_offsets = v_offsetsv.ptrw();
		memset(v_offsets, 0, sizeof(int) * base_size);

		int max_height = 0;

		for (int i = 0; i < item_count; i++) {
			//best fit
			SortItem &si = items[i];
			int best_idx = -1;
			int best_height = 0x7FFFFFFF;
			for (uint32_t j = 0; j <= base_size - si.size.width; j++) {
				int height = 0;
				for (int k = 0; k < si.size.width; k++) {
					int h = v_offsets[k + j];
					if (h > height) {
						height = h;
						if (height > best_height) {
							break; //already bad
						}
					}
				}

				if (height < best_height) {
					best_height = height;
					best_idx = j;
				}
			}

			//update
			for (int k = 0; k < si.size.width; k++) {
				v_offsets[k + best_idx] = best_height + si.size.height;
			}

			si.pos.x = best_idx;
			si.pos.y = best_height;

			if (si.pos.y + si.size.height > max_height) {
				max_height = si.pos.y + si.size.height;
			}
		}

		if ((uint32_t)max_height <= base_size * 2) {
			atlas_height = max_height;
			break; //good ratio, break;
		}

		base_size *= 2;
	}

	r_atlas_size.width = base_size * border;
	r_atlas_size.height = Math::nearest_power_of_2_templated(atlas_height * border);

	for (int i = 0; i < item_count; i++) {
		Rect2 uv_rect;
		uv_rect.position = items[i].pos * border;
		uv_rect.size = items[i].pixel_size;

		uv_rect.position /= Size2(r_atlas_size);
		uv_rect.size /= Size2(r_atlas_size);
		r_textures[items[i].texture].texture_rect = uv_rect;
		float max_mipmap = MIN(Math::floor(Math::log2(MAX(MIN(items[i].pixel_size.x, items[i].pixel_size.y), 1.0f))), r_mipmaps) - 1.0f;
		r_textures[items[i].texture].max_mipmap = max_mipmap;
	}
}

Lightmapper::BakeError LightmapGI::_bake_material(int p_mesh_index, const Size2i &p_size, Ref<Image> &r_albedo, Ref<Image> &r_emission, void *p_userdata) {
	BakeMaterialsUD *ud = static_cast<BakeMaterialsUD *>(p_userdata);
	ERR_FAIL_NULL_V(ud, Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	ERR_FAIL_NULL_V(ud->meshes, Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	ERR_FAIL_INDEX_V(p_mesh_index, ud->meshes->size(), Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	MeshesFound &mf = ud->meshes->write[p_mesh_index];
	TypedArray<RID> overrides;
	overrides.resize(mf.overrides.size());
	for (int i = 0; i < mf.overrides.size(); i++) {
		if (mf.overrides[i].is_valid()) {
			overrides[i] = mf.overrides[i]->get_rid();
		}
	}

	TypedArray<Image> images = RS::get_singleton()->bake_render_uv2(mf.mesh->get_rid(), overrides, p_size, ud->exposure_normalization);
	ERR_FAIL_COND_V(images.size() <= RSE::BAKE_CHANNEL_EMISSION, Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	Ref<Image> albedo = images[RSE::BAKE_CHANNEL_ALBEDO_ALPHA];
	Ref<Image> orm = images[RSE::BAKE_CHANNEL_ORM];
	r_emission = images[RSE::BAKE_CHANNEL_EMISSION];
	images.clear();
	ERR_FAIL_COND_V(albedo.is_null() || orm.is_null() || r_emission.is_null(), Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	if (albedo->get_format() != Image::FORMAT_RGBA8) {
		albedo->convert(Image::FORMAT_RGBA8);
	}
	if (orm->get_format() != Image::FORMAT_RGBA8) {
		orm->convert(Image::FORMAT_RGBA8);
	}

	Vector<uint8_t> albedo_alpha = albedo->get_data();
	Vector<uint8_t> orm_data = orm->get_data();
	ERR_FAIL_COND_V(albedo_alpha.size() != orm_data.size(), Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	Vector<uint8_t> diffuse_albedo;
	const uint32_t data_size = albedo_alpha.size();
	diffuse_albedo.resize(data_size);
	const uint8_t *r_albedo_alpha = albedo_alpha.ptr();
	const uint8_t *r_orm = orm_data.ptr();
	uint8_t *w_diffuse_albedo = diffuse_albedo.ptrw();
	for (uint32_t i = 0; i < data_size; i += 4) {
		w_diffuse_albedo[i + 0] = uint8_t(CLAMP(float(r_albedo_alpha[i + 0]) * (1.0 - float(r_orm[i + 2] / 255.0)), 0, 255));
		w_diffuse_albedo[i + 1] = uint8_t(CLAMP(float(r_albedo_alpha[i + 1]) * (1.0 - float(r_orm[i + 2] / 255.0)), 0, 255));
		w_diffuse_albedo[i + 2] = uint8_t(CLAMP(float(r_albedo_alpha[i + 2]) * (1.0 - float(r_orm[i + 2] / 255.0)), 0, 255));
		w_diffuse_albedo[i + 3] = r_albedo_alpha[i + 3];
	}

	r_albedo = Image::create_from_data(p_size.x, p_size.y, false, Image::FORMAT_RGBA8, diffuse_albedo);
	if (r_emission->get_format() != Image::FORMAT_RGBAH) {
		r_emission->convert(Image::FORMAT_RGBAH);
	}
	return Lightmapper::BAKE_OK;
}

LightmapGI::BakeError LightmapGI::bake(Node *p_from_node, String p_image_data_path, Lightmapper::BakeStepFunc p_bake_step, void *p_bake_userdata) {
	if (p_image_data_path.is_empty()) {
		if (get_light_data().is_null()) {
			return BAKE_ERROR_NO_SAVE_PATH;
		}

		p_image_data_path = get_light_data()->get_path();
		if (!p_image_data_path.is_resource_file()) {
			return BAKE_ERROR_NO_SAVE_PATH;
		}
	}

	Ref<Lightmapper> lightmapper = Lightmapper::create();
	ERR_FAIL_COND_V(lightmapper.is_null(), BAKE_ERROR_NO_LIGHTMAPPER);

	struct PreviousLightmapRestore {
		LightmapGI *owner = nullptr;
		Ref<LightmapGIData> data;
		Vector<String> light_texture_paths;
		Vector<String> shadow_texture_paths;
		bool restore = true;

		void restore_if_needed() {
			if (!restore || data.is_null()) {
				return;
			}
			TypedArray<TextureLayered> light_textures;
			for (const String &path : light_texture_paths) {
				Ref<TextureLayered> texture = ResourceLoader::load(path);
				if (texture.is_valid()) {
					light_textures.push_back(texture);
				}
			}
			TypedArray<TextureLayered> shadow_textures;
			for (const String &path : shadow_texture_paths) {
				Ref<TextureLayered> texture = ResourceLoader::load(path);
				if (texture.is_valid()) {
					shadow_textures.push_back(texture);
				}
			}
			data->set_lightmap_textures(light_textures);
			data->set_shadowmask_textures(shadow_textures);
			owner->set_light_data(data);
			restore = false;
		}

		~PreviousLightmapRestore() {
			restore_if_needed();
		}
	} previous_lightmap;

	previous_lightmap.owner = this;
	previous_lightmap.data = get_light_data();
	if (previous_lightmap.data.is_valid()) {
		const TypedArray<TextureLayered> light_textures = previous_lightmap.data->get_lightmap_textures();
		const TypedArray<TextureLayered> shadow_textures = previous_lightmap.data->get_shadowmask_textures();
		bool can_unload = true;
		for (int i = 0; i < light_textures.size(); i++) {
			Ref<TextureLayered> texture = light_textures[i];
			if (texture.is_null() || texture->get_path().is_empty()) {
				can_unload = false;
				break;
			}
			previous_lightmap.light_texture_paths.push_back(texture->get_path());
		}
		for (int i = 0; can_unload && i < shadow_textures.size(); i++) {
			Ref<TextureLayered> texture = shadow_textures[i];
			if (texture.is_null() || texture->get_path().is_empty()) {
				can_unload = false;
				break;
			}
			previous_lightmap.shadow_texture_paths.push_back(texture->get_path());
		}
		if (can_unload) {
			set_light_data(Ref<LightmapGIData>());
			previous_lightmap.data->set_lightmap_textures(TypedArray<TextureLayered>());
			previous_lightmap.data->set_shadowmask_textures(TypedArray<TextureLayered>());
			RenderingServer::get_singleton()->sync();
		} else {
			previous_lightmap.data = Ref<LightmapGIData>();
			previous_lightmap.light_texture_paths.clear();
			previous_lightmap.shadow_texture_paths.clear();
		}
	}

	BakeStepUD bsud;
	bsud.func = p_bake_step;
	bsud.ud = p_bake_userdata;
	bsud.from_percent = 0.2;
	bsud.to_percent = 0.8;

	if (p_bake_step) {
		p_bake_step(0.0, RTR("Finding meshes, lights and probes"), p_bake_userdata, true);
	}
	/* STEP 1, FIND MESHES, LIGHTS AND PROBES */
	Vector<Lightmapper::MeshData> mesh_data;
	Vector<MeshesFound> meshes_found;
	BakeMaterialsUD bake_materials_ud;
	bake_materials_ud.meshes = &meshes_found;
	Vector<LightsFound> lights_found;
	Vector<Vector3> probes_found;
	AABB bounds;
	{
		_find_meshes_and_lights(p_from_node ? p_from_node : get_parent(), meshes_found, lights_found, probes_found);

		if (meshes_found.is_empty()) {
			return BAKE_ERROR_NO_MESHES;
		}
		// create mesh data for insert

		//get the base material textures, help compute atlas size and bounds
		for (int m_i = 0; m_i < meshes_found.size(); m_i++) {
			if (p_bake_step) {
				float p = (float)(m_i) / meshes_found.size();
				p_bake_step(p * 0.1, vformat(RTR("Preparing geometry %d/%d"), m_i, meshes_found.size()), p_bake_userdata, false);
			}

			MeshesFound &mf = meshes_found.write[m_i];

			Size2i mesh_lightmap_size = mf.mesh->get_lightmap_size_hint();
			if (mesh_lightmap_size == Size2i(0, 0)) {
				// TODO we should compute a size if no lightmap hint is set, as we did in 3.x.
				// For now set to basic size to avoid crash.
				mesh_lightmap_size = Size2i(64, 64);
			}
			// Double lightmap texel density if downsampling is enabled, as the final texture size will be halved before saving lightmaps.
			Size2i lightmap_size = Size2i(Size2(mesh_lightmap_size) * mf.lightmap_scale * texel_scale) * (supersampling_enabled ? supersampling_factor : 1.0);
			ERR_FAIL_COND_V(lightmap_size.x == 0 || lightmap_size.y == 0, BAKE_ERROR_LIGHTMAP_TOO_SMALL);

			Lightmapper::MeshData md;
			md.lightmap_size = lightmap_size;
			md.material_index = m_i;

			{
				Dictionary d;
				d["path"] = mf.node_path;
				if (mf.subindex >= 0) {
					d["subindex"] = mf.subindex;
				}
				md.userdata = d;
			}

			//get geometry

			md.rt_transform = mf.xform;
			Basis normal_xform = mf.xform.basis.inverse().transposed();

			for (int i = 0; i < mf.mesh->get_surface_count(); i++) {
				if (mf.mesh->surface_get_primitive_type(i) != Mesh::PRIMITIVE_TRIANGLES) {
					continue;
				}
				Array a = mf.mesh->surface_get_arrays(i);
				Ref<Material> mat = i < mf.overrides.size() && mf.overrides[i].is_valid() ? mf.overrides[i] : mf.mesh->surface_get_material(i);
				RID mat_rid;
				if (mat.is_valid()) {
					mat_rid = mat->get_rid();
				}
				float alpha_scissor_threshold = -1.0f;
				Ref<BaseMaterial3D> base_material = mat;
				if (base_material.is_valid() && base_material->get_transparency() == BaseMaterial3D::TRANSPARENCY_ALPHA_SCISSOR) {
					alpha_scissor_threshold = base_material->get_alpha_scissor_threshold();
				}

				Vector<Vector3> vertices = a[Mesh::ARRAY_VERTEX];
				const Vector3 *vr = vertices.ptr();
				Vector<Vector2> uv = a[Mesh::ARRAY_TEX_UV2];
				const Vector2 *uvr = nullptr;
				Vector<Vector3> normals = a[Mesh::ARRAY_NORMAL];
				const Vector3 *nr = nullptr;
				Vector<int> index = a[Mesh::ARRAY_INDEX];

				ERR_CONTINUE(uv.is_empty());
				ERR_CONTINUE(normals.is_empty());

				uvr = uv.ptr();
				nr = normals.ptr();

				int facecount;
				const int *ir = nullptr;

				if (index.size()) {
					facecount = index.size() / 3;
					ir = index.ptr();
				} else {
					facecount = vertices.size() / 3;
				}

				for (int j = 0; j < facecount; j++) {
					md.alpha_scissor_threshold.push_back(alpha_scissor_threshold);
					uint32_t vidx[3];

					if (ir) {
						for (int k = 0; k < 3; k++) {
							vidx[k] = ir[j * 3 + k];
						}
					} else {
						for (int k = 0; k < 3; k++) {
							vidx[k] = j * 3 + k;
						}
					}

					for (int k = 0; k < 3; k++) {
						Vector3 v = mf.xform.xform(vr[vidx[k]]);
						if (bounds == AABB()) {
							bounds.position = v;
						} else {
							bounds.expand_to(v);
						}
						md.points.push_back(v);
						md.rt_points.push_back(vr[vidx[k]]);

						md.uv2.push_back(uvr[vidx[k]]);
						md.normal.push_back(normal_xform.xform(nr[vidx[k]]).normalized());
						md.material.push_back(mat_rid);
					}
				}
			}

			mesh_data.push_back(md);
		}
	}

	/* STEP 2, CREATE PROBES */

	if (p_bake_step) {
		p_bake_step(0.3, RTR("Creating probes"), p_bake_userdata, true);
	}

	//bounds need to include the user probes
	for (int i = 0; i < probes_found.size(); i++) {
		bounds.expand_to(probes_found[i]);
	}

	bounds.grow_by(bounds.size.length() * 0.001);

	if (gen_probes == GENERATE_PROBES_DISABLED) {
		// generate 8 probes on bound endpoints
		for (int i = 0; i < 8; i++) {
			probes_found.push_back(bounds.get_endpoint(i));
		}
	} else {
		// detect probes from geometry
		static const int subdiv_values[6] = { 0, 4, 8, 16, 32 };
		int subdiv = subdiv_values[gen_probes];

		float subdiv_cell_size;
		Vector3i bound_limit;
		{
			int longest_axis = bounds.get_longest_axis_index();
			subdiv_cell_size = bounds.size[longest_axis] / subdiv;
			int axis_n1 = (longest_axis + 1) % 3;
			int axis_n2 = (longest_axis + 2) % 3;

			bound_limit[longest_axis] = subdiv;
			bound_limit[axis_n1] = int(Math::ceil(bounds.size[axis_n1] / subdiv_cell_size));
			bound_limit[axis_n2] = int(Math::ceil(bounds.size[axis_n2] / subdiv_cell_size));
			//compensate bounds
			bounds.size[axis_n1] = bound_limit[axis_n1] * subdiv_cell_size;
			bounds.size[axis_n2] = bound_limit[axis_n2] * subdiv_cell_size;
		}

		GenProbesOctree octree;
		octree.size = subdiv;

		const int mesh_data_size = mesh_data.size();
		for (int i = 0; i < mesh_data_size; i++) {
			if (p_bake_step) {
				float p = (float)(i) / mesh_data_size;
				p_bake_step(0.3 + p * 0.1, vformat(RTR("Creating probes from mesh %d/%d"), i, mesh_data_size), p_bake_userdata, false);
			}

			for (int j = 0; j < mesh_data[i].points.size(); j += 3) {
				Vector3 points[3] = { mesh_data[i].points[j + 0] - bounds.position, mesh_data[i].points[j + 1] - bounds.position, mesh_data[i].points[j + 2] - bounds.position };
				_plot_triangle_into_octree(&octree, subdiv_cell_size, points);
			}
		}

		LocalVector<Vector3> new_probe_positions;
		HashMap<Vector3i, bool> positions_used;
		for (uint32_t i = 0; i < 8; i++) { //insert bounding endpoints
			Vector3i pos;
			if (i & 1) {
				pos.x += bound_limit.x;
			}
			if (i & 2) {
				pos.y += bound_limit.y;
			}
			if (i & 4) {
				pos.z += bound_limit.z;
			}

			positions_used[pos] = true;
			Vector3 real_pos = bounds.position + Vector3(pos) * subdiv_cell_size; //use same formula for numerical stability
			new_probe_positions.push_back(real_pos);
		}
		//skip first level, since probes are always added at bounds endpoints anyway (code above this)
		for (int i = 0; i < 8; i++) {
			if (octree.children[i]) {
				_gen_new_positions_from_octree(octree.children[i], subdiv_cell_size, probes_found, new_probe_positions, positions_used, bounds);
			}
		}

		for (const Vector3 &position : new_probe_positions) {
			probes_found.push_back(position);
		}
	}

	const bool use_physical_light_units = GLOBAL_GET("rendering/lights_and_shadows/use_physical_light_units");
	const float reference_exposure_normalization = use_physical_light_units ? RS::CAMERA_EXPOSURE_NORMALIZATION_REFERENCE : 1.0f;
	// LightmapGI camera attributes override the scene attributes for baking.
	Ref<CameraAttributes> bake_camera_attributes = camera_attributes;
	if (bake_camera_attributes.is_null()) {
		Ref<World3D> world = get_world_3d();
		if (world.is_valid()) {
			bake_camera_attributes = world->get_camera_attributes();
		}
	}

	float exposure_normalization = reference_exposure_normalization;
	if (bake_camera_attributes.is_valid()) {
		exposure_normalization = bake_camera_attributes->get_exposure_multiplier();
		if (use_physical_light_units) {
			exposure_normalization *= bake_camera_attributes->calculate_exposure_normalization();
		}
	}
	bake_materials_ud.exposure_normalization = exposure_normalization;

	// Add everything to lightmapper
	if (p_bake_step) {
		p_bake_step(0.4, RTR("Preparing Lightmapper"), p_bake_userdata, true);
	}

	{
		Size2i area_light_atlas_size;
		int area_light_atlas_mipmaps = 1;
		HashMap<Ref<Texture2D>, AreaLightAtlasTexture> area_light_atlas_textures;
		PackedByteArray area_light_atlas_data;
		_build_area_light_texture_atlas(lights_found, area_light_atlas_textures, area_light_atlas_size, area_light_atlas_mipmaps);
		if (area_light_atlas_textures.size() > 0) {
			TypedArray<RID> area_light_textures;
			TypedArray<Rect2> area_light_texture_rects;
			for (const KeyValue<Ref<Texture2D>, AreaLightAtlasTexture> &E : area_light_atlas_textures) {
				area_light_textures.push_back(E.key->get_rid());
				area_light_texture_rects.push_back(E.value.texture_rect);
			}
			area_light_atlas_data = RS::get_singleton()->bake_render_area_light_atlas(area_light_textures, area_light_texture_rects, area_light_atlas_size, area_light_atlas_mipmaps);
		} else {
			area_light_atlas_data.resize_initialized(4); // 1 pixel
		}
		lightmapper->add_area_light_atlas(area_light_atlas_size, area_light_atlas_mipmaps, area_light_atlas_data);

		if (!lightmapper->supports_bake_material_func()) {
			for (int i = 0; i < mesh_data.size(); i++) {
				Lightmapper::MeshData &md = mesh_data.write[i];
				Lightmapper::BakeError err = _bake_material(i, md.lightmap_size, md.albedo_on_uv2, md.emission_on_uv2, &bake_materials_ud);
				if (err != Lightmapper::BAKE_OK) {
					return BAKE_ERROR_CANT_CREATE_IMAGE;
				}
			}
		} else {
			lightmapper->set_bake_material_func(_bake_material, &bake_materials_ud);
		}

		for (int i = 0; i < mesh_data.size(); i++) {
			lightmapper->add_mesh(mesh_data[i]);
		}
		// Lightmapper owns the geometry and material images now. Drop this second
		// set of references so sources can be released as each mesh is atlased.
		mesh_data.clear();
		for (int i = 0; i < lights_found.size(); i++) {
			Light3D *light = lights_found[i].light;
			if (light->is_editor_only()) {
				// Don't include editor-only lights in the lightmap bake,
				// as this results in inconsistent visuals when running the project.
				continue;
			}

			Transform3D xf = lights_found[i].xform;

			// For the lightmapper, the indirect energy represents the multiplier for the indirect bounces caused by the light, so the value is not converted when using physical units.
			float indirect_energy = light->get_param(Light3D::PARAM_INDIRECT_ENERGY);
			Color linear_color = light->get_color().srgb_to_linear();
			const RSE::LightType light_type = light->get_light_type();
			const AreaLight3D *area_light = Object::cast_to<AreaLight3D>(light);
			const Vector2 area_size = area_light ? area_light->get_area_size() : Vector2(1.0f, 1.0f);
			float energy = light_energy_to_intensity(light_type, light->get_param(Light3D::PARAM_ENERGY), light->get_param(Light3D::PARAM_INTENSITY), use_physical_light_units, light->get_param(Light3D::PARAM_SPOT_FLUX_SCALE), area_light && area_light->is_area_normalizing_energy(), area_size.x * area_size.y);
			// Realtime materials apply the Lambert BRDF factor. The lightmapper
			// evaluates the cosine directly, so include 1 / PI in its input.
			energy /= Math::PI;
			if (use_physical_light_units) {
				linear_color *= light->get_correlated_color().srgb_to_linear();
			}

			if (Object::cast_to<DirectionalLight3D>(light)) {
				DirectionalLight3D *l = Object::cast_to<DirectionalLight3D>(light);
				if (l->get_sky_mode() != DirectionalLight3D::SKY_MODE_SKY_ONLY) {
					lightmapper->add_directional_light(light->get_name(), light->get_bake_mode() == Light3D::BAKE_STATIC, -xf.basis.get_column(Vector3::AXIS_Z).normalized(), linear_color, energy, indirect_energy, l->get_param(Light3D::PARAM_SIZE), l->get_param(Light3D::PARAM_SHADOW_BLUR));
				}
			} else if (Object::cast_to<OmniLight3D>(light)) {
				OmniLight3D *l = Object::cast_to<OmniLight3D>(light);
				Rect2 projector_rect;
				if (light->get_bake_mode() == Light3D::BAKE_STATIC && light->get_projector().is_valid()) {
					projector_rect = area_light_atlas_textures[light->get_projector()].texture_rect;
				}
				lightmapper->add_omni_light(light->get_name(), light->get_bake_mode() == Light3D::BAKE_STATIC, xf.origin, linear_color, energy, indirect_energy, l->get_param(Light3D::PARAM_RANGE), l->get_param(Light3D::PARAM_ATTENUATION), l->get_param(Light3D::PARAM_RANGE_FADE_START), l->get_param(Light3D::PARAM_SIZE), l->get_param(Light3D::PARAM_SHADOW_BLUR), xf.basis, projector_rect);
			} else if (Object::cast_to<SpotLight3D>(light)) {
				SpotLight3D *l = Object::cast_to<SpotLight3D>(light);
				Rect2 projector_rect;
				if (light->get_bake_mode() == Light3D::BAKE_STATIC && light->get_projector().is_valid()) {
					projector_rect = area_light_atlas_textures[light->get_projector()].texture_rect;
				}
				lightmapper->add_spot_light(light->get_name(), light->get_bake_mode() == Light3D::BAKE_STATIC, xf.origin, -xf.basis.get_column(Vector3::AXIS_Z).normalized(), linear_color, energy, indirect_energy, l->get_param(Light3D::PARAM_RANGE), l->get_param(Light3D::PARAM_ATTENUATION), l->get_param(Light3D::PARAM_RANGE_FADE_START), l->get_param(Light3D::PARAM_SPOT_ANGLE), l->get_param(Light3D::PARAM_SPOT_INNER_ANGLE), l->get_param(Light3D::PARAM_SPOT_ATTENUATION), l->get_param(Light3D::PARAM_SIZE), l->get_param(Light3D::PARAM_SHADOW_BLUR), xf.basis, projector_rect);
			} else if (Object::cast_to<AreaLight3D>(light)) {
				AreaLight3D *l = Object::cast_to<AreaLight3D>(light);
				Vector3 area_vec_x = xf.basis.get_column(Vector3::AXIS_X).normalized() * l->get_area_size().x;
				Vector3 area_vec_y = xf.basis.get_column(Vector3::AXIS_Y).normalized() * l->get_area_size().y;
				AreaLightAtlasTexture tex;
				if (l->get_area_texture().is_valid()) {
					tex = area_light_atlas_textures[l->get_area_texture()];
				}
				lightmapper->add_area_light(light->get_name(), light->get_bake_mode() == Light3D::BAKE_STATIC, xf.origin, -xf.basis.get_column(Vector3::AXIS_Z).normalized(), linear_color, energy, indirect_energy, l->get_param(Light3D::PARAM_RANGE), l->get_param(Light3D::PARAM_ATTENUATION), l->get_param(Light3D::PARAM_RANGE_FADE_START), area_vec_x, area_vec_y, l->get_param(Light3D::PARAM_SIZE), l->get_param(Light3D::PARAM_SHADOW_BLUR), tex.texture_rect, tex.max_mipmap);
			}
		}
		for (int i = 0; i < probes_found.size(); i++) {
			lightmapper->add_probe(probes_found[i]);
		}
	}

	Ref<Image> environment_image;
	Basis environment_transform;

	// Add everything to lightmapper
	if (environment_mode != ENVIRONMENT_MODE_DISABLED) {
		if (p_bake_step) {
			p_bake_step(4.1, RTR("Preparing Environment"), p_bake_userdata, true);
		}

		environment_transform = get_global_transform().basis;

		switch (environment_mode) {
			case ENVIRONMENT_MODE_DISABLED: {
				//nothing
			} break;
			case ENVIRONMENT_MODE_SCENE: {
				Ref<World3D> world = get_world_3d();
				if (world.is_valid()) {
					Ref<Environment> env = world->get_environment();
					if (env.is_null()) {
						env = world->get_fallback_environment();
					}

					if (env.is_valid()) {
						environment_image = RS::get_singleton()->environment_bake_panorama(env->get_rid(), true, Size2i(128, 64));
						environment_transform = Basis::from_euler(env->get_sky_rotation()).inverse();
					}
				}
			} break;
			case ENVIRONMENT_MODE_CUSTOM_SKY: {
				if (environment_custom_sky.is_valid()) {
					environment_image = RS::get_singleton()->sky_bake_panorama(environment_custom_sky->get_rid(), environment_custom_energy, true, Size2i(128, 64));
				}

			} break;
			case ENVIRONMENT_MODE_CUSTOM_COLOR: {
				environment_image.instantiate();
				environment_image->initialize_data(128, 64, false, Image::FORMAT_RGBAF);
				Color c = environment_custom_color;
				c.r *= environment_custom_energy;
				c.g *= environment_custom_energy;
				c.b *= environment_custom_energy;
				environment_image->fill(c);

			} break;
		}
	}

	// The panorama is generated at the renderer's reference exposure, while
	// direct and emissive lighting use the selected bake exposure.
	const float environment_exposure_multiplier = exposure_normalization / reference_exposure_normalization;

	Lightmapper::BakeError bake_err = lightmapper->bake(Lightmapper::BakeQuality(bake_quality), use_denoiser, denoiser_strength, denoiser_range, bounces,
			bounce_indirect_energy, bias, bake_ao, ao_distance, ao_strength, ao_light_affect, ao_samples, max_texture_size, directional, shadowmask_mode != LightmapGIData::SHADOWMASK_MODE_NONE, use_texture_for_bounces,
			Lightmapper::GenerateProbes(gen_probes), environment_image, environment_transform, _lightmap_bake_step_function, &bsud, exposure_normalization, environment_exposure_multiplier, (supersampling_enabled ? supersampling_factor : 1));

	if (bake_err == Lightmapper::BAKE_ERROR_TEXTURE_EXCEEDS_MAX_SIZE) {
		return BAKE_ERROR_TEXTURE_SIZE_TOO_SMALL;
	} else if (bake_err == Lightmapper::BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES) {
		return BAKE_ERROR_MESHES_INVALID;
	} else if (bake_err == Lightmapper::BAKE_ERROR_ATLAS_TOO_SMALL) {
		return BAKE_ERROR_ATLAS_TOO_SMALL;
	} else if (bake_err == Lightmapper::BAKE_ERROR_USER_ABORTED) {
		return BAKE_ERROR_USER_ABORTED;
	} else if (bake_err == Lightmapper::BAKE_ERROR_TEXTURE_EXCEEDS_DEVICE_LIMIT) {
		return BAKE_ERROR_TEXTURE_EXCEEDS_DEVICE_LIMIT;
	}

	// POSTBAKE: Save Textures.
	TypedArray<TextureLayered> lightmap_textures;
	TypedArray<TextureLayered> shadowmask_textures;

	const String texture_filename = p_image_data_path.get_basename();
	const int shadowmask_texture_count = lightmapper->get_shadowmask_texture_count();
	const bool save_shadowmask = shadowmask_mode != LightmapGIData::SHADOWMASK_MODE_NONE && shadowmask_texture_count > 0;

	// Save the lightmap atlases.
	BakeError save_err = _save_and_reimport_atlas_textures(lightmapper, texture_filename, lightmap_textures, false);
	ERR_FAIL_COND_V(save_err != BAKE_ERROR_OK, save_err);

	if (save_shadowmask) {
		// Save the shadowmask atlases.
		save_err = _save_and_reimport_atlas_textures(lightmapper, texture_filename + "_shadow", shadowmask_textures, true);
		ERR_FAIL_COND_V(save_err != BAKE_ERROR_OK, save_err);
	}

	// POSTBAKE: Save Light Data.
	Ref<LightmapGIData> gi_data;

	if (get_light_data().is_valid()) {
		gi_data = get_light_data();
		set_light_data(Ref<LightmapGIData>()); // Clear.
		gi_data->clear();

	} else {
		gi_data.instantiate();
	}

	gi_data->set_lightmap_textures(lightmap_textures);

	if (save_shadowmask) {
		gi_data->set_shadowmask_textures(shadowmask_textures);
	} else {
		gi_data->clear_shadowmask_textures();
	}

	gi_data->set_uses_spherical_harmonics(directional);
	gi_data->_set_uses_packed_directional(directional); // New SH lightmaps are packed automatically.

	for (int i = 0; i < lightmapper->get_bake_mesh_count(); i++) {
		Dictionary d = lightmapper->get_bake_mesh_userdata(i);
		NodePath np = d["path"];
		int32_t subindex = -1;
		if (d.has("subindex")) {
			subindex = d["subindex"];
		}

		Rect2 uv_scale = lightmapper->get_bake_mesh_uv_scale(i);
		int slice_index = lightmapper->get_bake_mesh_texture_slice(i);
		gi_data->add_user(np, uv_scale, slice_index, subindex);
	}

	int probe_count = lightmapper->get_bake_probe_count();

	// Probe SH may change between bakes.
	LocalVector<Color> probe_sh;
	LocalVector<Vector3> probe_points;
	probe_sh.resize(probe_count * 9);
	probe_points.resize(probe_count);

	uint32_t bake_probe_hash = HASH_MURMUR3_SEED;
	for (int i = 0; i < probe_count; i++) {
		// Calculate the hash from probe positions.
		Vector3 point = lightmapper->get_bake_probe_point(i);
		bake_probe_hash = hash_murmur3_one_double(point.x, bake_probe_hash);
		bake_probe_hash = hash_murmur3_one_double(point.y, bake_probe_hash);
		bake_probe_hash = hash_murmur3_one_double(point.z, bake_probe_hash);

		probe_points[i] = point;
		Vector<Color> colors = lightmapper->get_bake_probe_sh(i);
		ERR_CONTINUE(colors.size() != 9);
		for (int j = 0; j < 9; j++) {
			probe_sh[i * 9 + j] = colors[j];
		}
	}

	// If the probe hash doesn't match, build the BSP tree from scratch.
	if (bake_probe_hash != gi_data->get_lightprobe_hash()) {
		// Obtain solved simplices.
		if (p_bake_step) {
			p_bake_step(0.8, RTR("Generating Probe Volumes"), p_bake_userdata, true);
		}

		const uint64_t delaunay_start = OS::get_singleton()->get_ticks_usec();
		Vector<Delaunay3D::OutputSimplex> solved_simplices = Delaunay3D::tetrahedralize(Vector<Vector3>(probe_points));
		const uint64_t topology_start = OS::get_singleton()->get_ticks_usec();
		int64_t simplex_count = solved_simplices.size();

		LocalVector<BSPSimplex> bsp_simplices;
		LocalVector<BSPFace> bsp_faces;
		LocalVector<Plane> bsp_planes;
		LocalVector<int32_t> bsp_simplex_indices;
		PackedInt32Array tetrahedrons;
		bsp_simplices.reserve(simplex_count);
		bsp_simplex_indices.reserve(simplex_count);
		tetrahedrons.resize(simplex_count * 4);
		{
			ProbePlaneIndex plane_index;
			HashMap<Vector3i, int> face_indices;
			int32_t *tetrahedrons_write = tetrahedrons.ptrw();
			for (int i = 0; i < simplex_count; i++) {
				BSPSimplex bsp_simplex;
				for (int j = 0; j < 4; j++) {
					bsp_simplex.vertices[j] = solved_simplices[i].points[j];
					tetrahedrons_write[i * 4 + j] = solved_simplices[i].points[j];
				}
				for (int j = 0; j < 4; j++) {
					static const int face_order[4][3] = {
						{ 0, 1, 2 },
						{ 0, 2, 3 },
						{ 0, 1, 3 },
						{ 1, 2, 3 }
					};
					Vector3i face_key(bsp_simplex.vertices[face_order[j][0]], bsp_simplex.vertices[face_order[j][1]], bsp_simplex.vertices[face_order[j][2]]);
					const Plane plane(probe_points[face_key.x], probe_points[face_key.y], probe_points[face_key.z]);
					bsp_simplex.face_planes[j] = plane;
					bsp_simplex.planes[j] = plane_index.get_or_insert(plane, bsp_planes);
					if (face_key.x > face_key.y) {
						SWAP(face_key.x, face_key.y);
					}
					if (face_key.y > face_key.z) {
						SWAP(face_key.y, face_key.z);
					}
					if (face_key.x > face_key.y) {
						SWAP(face_key.x, face_key.y);
					}
					int *face_index = face_indices.getptr(face_key);
					if (!face_index) {
						bsp_simplex.faces[j] = bsp_faces.size();
						face_indices.insert(face_key, bsp_faces.size());
						BSPFace face;
						face.simplices[0] = i;
						bsp_faces.push_back(face);
					} else {
						bsp_simplex.faces[j] = *face_index;
						BSPFace &face = bsp_faces[*face_index];
						if (face.simplices[1] == -1) {
							face.simplices[1] = i;
						} else {
							face.manifold = false; // Keep the conservative BSP path.
						}
					}
				}
				bsp_simplex_indices.push_back(i);
				bsp_simplices.push_back(bsp_simplex);
			}
		}

		const uint64_t topology_end = OS::get_singleton()->get_ticks_usec();

//#define DEBUG_SIMPLICES_AS_OBJ_FILE
#ifdef DEBUG_SIMPLICES_AS_OBJ_FILE
		{
			Ref<FileAccess> f = FileAccess::open("res://bsp.obj", FileAccess::WRITE);
			for (uint32_t i = 0; i < bsp_simplices.size(); i++) {
				f->store_line("o Simplex" + itos(i));
				for (int j = 0; j < 4; j++) {
					f->store_line(vformat("v %f %f %f", probe_points[bsp_simplices[i].vertices[j]].x, probe_points[bsp_simplices[i].vertices[j]].y, probe_points[bsp_simplices[i].vertices[j]].z));
				}
				static const int face_order[4][3] = {
					{ 1, 2, 3 },
					{ 1, 3, 4 },
					{ 1, 2, 4 },
					{ 2, 3, 4 }
				};

				for (int j = 0; j < 4; j++) {
					f->store_line(vformat("f %d %d %d", 4 * i + face_order[j][0], 4 * i + face_order[j][1], 4 * i + face_order[j][2]));
				}
			}
		}
#endif

		LocalVector<BSPNode> bsp_nodes;
		LocalVector<int32_t> planes_tested;
		planes_tested.resize(bsp_planes.size());
		for (int &index : planes_tested) {
			index = 0x7FFFFFFF;
		}

		if (p_bake_step) {
			p_bake_step(0.9, RTR("Generating Probe Acceleration Structures"), p_bake_userdata, true);
		}

		// Compute a BSP tree of the simplices, so it's easy to find the exact one.
		BSPPointCache point_cache;
		point_cache.versions.resize_initialized(probe_points.size());
		point_cache.sides.resize(probe_points.size());
		const uint64_t bsp_start = OS::get_singleton()->get_ticks_usec();
		_compute_bsp_tree(probe_points, planes_tested, bsp_simplices, bsp_simplex_indices, bsp_nodes, bsp_faces, point_cache);
		const uint64_t bsp_end = OS::get_singleton()->get_ticks_usec();

		PackedInt32Array bsp_array;
		bsp_array.resize(bsp_nodes.size() * 6); // six 32 bits values used for each BSP node
		{
			float *fptr = (float *)bsp_array.ptrw();
			int32_t *iptr = (int32_t *)bsp_array.ptrw();
			for (uint32_t i = 0; i < bsp_nodes.size(); i++) {
				fptr[i * 6 + 0] = bsp_nodes[i].plane.normal.x;
				fptr[i * 6 + 1] = bsp_nodes[i].plane.normal.y;
				fptr[i * 6 + 2] = bsp_nodes[i].plane.normal.z;
				fptr[i * 6 + 3] = bsp_nodes[i].plane.d;
				iptr[i * 6 + 4] = bsp_nodes[i].over;
				iptr[i * 6 + 5] = bsp_nodes[i].under;
			}
//#define DEBUG_BSP_TREE
#ifdef DEBUG_BSP_TREE
			Ref<FileAccess> f = FileAccess::open("res://bsp.txt", FileAccess::WRITE);
			for (uint32_t i = 0; i < bsp_nodes.size(); i++) {
				f->store_line(itos(i) + " - plane: " + bsp_nodes[i].plane + " over: " + itos(bsp_nodes[i].over) + " under: " + itos(bsp_nodes[i].under));
			}
#endif
		}

		int shared_faces = 0;
		for (const BSPFace &face : bsp_faces) {
			shared_faces += face.simplices[1] != -1;
		}
		print_line(vformat("Lightmap probe volume: probes=%d, tetrahedra=%d, faces=%d, shared_faces=%d, planes=%d, bsp_nodes=%d; delaunay=%.3fs, topology=%.3fs, bsp=%.3fs.",
				probe_count, simplex_count, bsp_faces.size(), shared_faces, bsp_planes.size(), bsp_nodes.size(),
				double(topology_start - delaunay_start) / 1e6, double(topology_end - topology_start) / 1e6, double(bsp_end - bsp_start) / 1e6));
		gi_data->set_capture_data(bounds, interior, Vector<Vector3>(probe_points), Vector<Color>(probe_sh), tetrahedrons, bsp_array, exposure_normalization, bake_probe_hash);
	} else {
		print_verbose("Lightmap probe volume: reusing tetrahedra and BSP for unchanged probe positions.");
		gi_data->set_capture_data(bounds, interior, Vector<Vector3>(probe_points), Vector<Color>(probe_sh), gi_data->get_capture_tetrahedra(), gi_data->get_capture_bsp_tree(), exposure_normalization, bake_probe_hash);
	}

	gi_data->set_path(p_image_data_path, true);
	Error err = ResourceSaver::save(gi_data);

	if (err != OK) {
		return BAKE_ERROR_CANT_CREATE_IMAGE;
	}

	previous_lightmap.restore = false;
	set_light_data(gi_data);
	update_configuration_warnings();

	return BAKE_ERROR_OK;
}

void LightmapGI::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_POST_ENTER_TREE: {
			if (light_data.is_valid()) {
				ERR_FAIL_COND_MSG(
						light_data->is_using_spherical_harmonics() && !light_data->_is_using_packed_directional(),
						vformat(
								"%s (%s): The directional lightmap textures are stored in a format that isn't supported anymore. Please bake lightmaps again to make lightmaps display from this node again.",
								get_light_data()->get_path(), get_name()));

				if (last_owner && last_owner != get_owner()) {
					light_data->clear_users();
				}

				_assign_lightmaps();
			}
		} break;

		case NOTIFICATION_EXIT_TREE: {
			last_owner = get_owner();

			if (light_data.is_valid()) {
				_clear_lightmaps();
			}
		} break;
	}
}

void LightmapGI::_assign_lightmaps() {
	ERR_FAIL_COND(light_data.is_null());

	Vector<String> missing_node_paths;

	for (int i = 0; i < light_data->get_user_count(); i++) {
		NodePath user_path = light_data->get_user_path(i);
		Node *node = get_node_or_null(user_path);
		if (!node) {
			missing_node_paths.push_back(String(user_path));
			continue;
		}
		int instance_idx = light_data->get_user_sub_instance(i);
		if (instance_idx >= 0) {
			RID instance_id = node->call("get_bake_mesh_instance", instance_idx);
			if (instance_id.is_valid()) {
				RS::get_singleton()->instance_geometry_set_lightmap(instance_id, get_instance(), light_data->get_user_lightmap_uv_scale(i), light_data->get_user_lightmap_slice_index(i));
			}
		} else {
			VisualInstance3D *vi = Object::cast_to<VisualInstance3D>(node);
			ERR_CONTINUE(!vi);
			RS::get_singleton()->instance_geometry_set_lightmap(vi->get_instance(), get_instance(), light_data->get_user_lightmap_uv_scale(i), light_data->get_user_lightmap_slice_index(i));
		}
	}

	if (!missing_node_paths.is_empty()) {
		String missing_paths_text;
		if (missing_node_paths.size() <= 3) {
			missing_paths_text = String(", ").join(missing_node_paths);
		} else {
			missing_paths_text = vformat("%s and %d more", String(", ").join(missing_node_paths.slice(0, 3)), missing_node_paths.size() - 3);
		}
		WARN_PRINT(vformat("%s couldn't find previously baked nodes and needs a rebake (missing nodes: %s).", get_name(), missing_paths_text));
	}
}

void LightmapGI::_clear_lightmaps() {
	ERR_FAIL_COND(light_data.is_null());
	for (int i = 0; i < light_data->get_user_count(); i++) {
		Node *node = get_node_or_null(light_data->get_user_path(i));
		if (!node) {
			continue;
		}
		int instance_idx = light_data->get_user_sub_instance(i);
		if (instance_idx >= 0) {
			RID instance_id = node->call("get_bake_mesh_instance", instance_idx);
			if (instance_id.is_valid()) {
				RS::get_singleton()->instance_geometry_set_lightmap(instance_id, RID(), Rect2(), 0);
			}
		} else {
			VisualInstance3D *vi = Object::cast_to<VisualInstance3D>(node);
			ERR_CONTINUE(!vi);
			RS::get_singleton()->instance_geometry_set_lightmap(vi->get_instance(), RID(), Rect2(), 0);
		}
	}
}

void LightmapGI::set_light_data(const Ref<LightmapGIData> &p_data) {
	if (light_data.is_valid()) {
		if (is_inside_tree()) {
			_clear_lightmaps();
		}
		set_base(RID());
	}
	light_data = p_data;

	if (light_data.is_valid()) {
		set_base(light_data->get_rid());
		if (is_inside_tree()) {
			_assign_lightmaps();
		}
		light_data->update_shadowmask_mode(shadowmask_mode);
		light_data->update_specular_intensity(specular_intensity);
		_update_color_adjustments();
	}

	update_gizmos();
}

Ref<LightmapGIData> LightmapGI::get_light_data() const {
	return light_data;
}

void LightmapGI::set_bake_quality(BakeQuality p_quality) {
	bake_quality = p_quality;
}

LightmapGI::BakeQuality LightmapGI::get_bake_quality() const {
	return bake_quality;
}

AABB LightmapGI::get_aabb() const {
	return AABB();
}

void LightmapGI::set_use_denoiser(bool p_enable) {
	use_denoiser = p_enable;
	notify_property_list_changed();
}

bool LightmapGI::is_using_denoiser() const {
	return use_denoiser;
}

void LightmapGI::set_denoiser_strength(float p_denoiser_strength) {
	denoiser_strength = p_denoiser_strength;
}

float LightmapGI::get_denoiser_strength() const {
	return denoiser_strength;
}

void LightmapGI::set_denoiser_range(int p_denoiser_range) {
	denoiser_range = p_denoiser_range;
}

int LightmapGI::get_denoiser_range() const {
	return denoiser_range;
}

void LightmapGI::set_directional(bool p_enable) {
	directional = p_enable;

	notify_property_list_changed();
}

bool LightmapGI::is_directional() const {
	return directional;
}

void LightmapGI::set_shadowmask_mode(LightmapGIData::ShadowmaskMode p_mode) {
	shadowmask_mode = p_mode;
	if (light_data.is_valid()) {
		light_data->update_shadowmask_mode(p_mode);
	}

	update_configuration_warnings();
}

LightmapGIData::ShadowmaskMode LightmapGI::get_shadowmask_mode() const {
	return shadowmask_mode;
}

void LightmapGI::set_use_texture_for_bounces(bool p_enable) {
	use_texture_for_bounces = p_enable;
}

bool LightmapGI::is_using_texture_for_bounces() const {
	return use_texture_for_bounces;
}

void LightmapGI::set_interior(bool p_enable) {
	interior = p_enable;
}

bool LightmapGI::is_interior() const {
	return interior;
}

void LightmapGI::set_environment_mode(EnvironmentMode p_mode) {
	environment_mode = p_mode;
	notify_property_list_changed();
}

LightmapGI::EnvironmentMode LightmapGI::get_environment_mode() const {
	return environment_mode;
}

void LightmapGI::set_environment_custom_sky(const Ref<Sky> &p_sky) {
	environment_custom_sky = p_sky;
}

Ref<Sky> LightmapGI::get_environment_custom_sky() const {
	return environment_custom_sky;
}

void LightmapGI::set_environment_custom_color(const Color &p_color) {
	environment_custom_color = p_color;
}

Color LightmapGI::get_environment_custom_color() const {
	return environment_custom_color;
}

void LightmapGI::set_environment_custom_energy(float p_energy) {
	environment_custom_energy = p_energy;
}

float LightmapGI::get_environment_custom_energy() const {
	return environment_custom_energy;
}

void LightmapGI::set_bounces(int p_bounces) {
	ERR_FAIL_COND(p_bounces < 0 || p_bounces > 16);
	bounces = p_bounces;
}

int LightmapGI::get_bounces() const {
	return bounces;
}

void LightmapGI::set_bounce_indirect_energy(float p_indirect_energy) {
	ERR_FAIL_COND(p_indirect_energy < 0.0);
	bounce_indirect_energy = p_indirect_energy;
}

float LightmapGI::get_bounce_indirect_energy() const {
	return bounce_indirect_energy;
}

void LightmapGI::set_bias(float p_bias) {
	ERR_FAIL_COND(p_bias < 0.00001);
	bias = p_bias;
}

float LightmapGI::get_bias() const {
	return bias;
}

void LightmapGI::set_bake_ao(bool p_enable) {
	bake_ao = p_enable;
	notify_property_list_changed();
}

bool LightmapGI::is_baking_ao() const {
	return bake_ao;
}

void LightmapGI::set_ao_distance(float p_distance) {
	ERR_FAIL_COND(p_distance <= 0.0);
	ao_distance = p_distance;
}

float LightmapGI::get_ao_distance() const {
	return ao_distance;
}

void LightmapGI::set_ao_strength(float p_strength) {
	ERR_FAIL_COND(p_strength < 0.0);
	ao_strength = p_strength;
}

float LightmapGI::get_ao_strength() const {
	return ao_strength;
}

void LightmapGI::set_ao_light_affect(float p_light_affect) {
	ERR_FAIL_COND(p_light_affect < 0.0 || p_light_affect > 1.0);
	ao_light_affect = p_light_affect;
}

float LightmapGI::get_ao_light_affect() const {
	return ao_light_affect;
}

void LightmapGI::set_ao_samples(int p_samples) {
	ERR_FAIL_COND(p_samples < 1 || p_samples > 1024);
	ao_samples = p_samples;
}

int LightmapGI::get_ao_samples() const {
	return ao_samples;
}

void LightmapGI::set_texel_scale(float p_multiplier) {
	ERR_FAIL_COND(p_multiplier < (0.01 - CMP_EPSILON));
	texel_scale = p_multiplier;
}

float LightmapGI::get_texel_scale() const {
	return texel_scale;
}

void LightmapGI::set_max_texture_size(int p_size) {
	ERR_FAIL_COND_MSG(p_size < 2048, vformat("The LightmapGI maximum texture size supplied (%d) is too small. The minimum allowed value is 2048.", p_size));
	ERR_FAIL_COND_MSG(p_size > 16384, vformat("The LightmapGI maximum texture size supplied (%d) is too large. The maximum allowed value is 16384.", p_size));
	max_texture_size = p_size;
}

int LightmapGI::get_max_texture_size() const {
	return max_texture_size;
}

void LightmapGI::set_supersampling_enabled(bool p_enable) {
	supersampling_enabled = p_enable;

	notify_property_list_changed();
}

bool LightmapGI::is_supersampling_enabled() const {
	return supersampling_enabled;
}

void LightmapGI::set_supersampling_factor(float p_factor) {
	ERR_FAIL_COND(p_factor < 1);

	supersampling_factor = p_factor;
}

float LightmapGI::get_supersampling_factor() const {
	return supersampling_factor;
}

void LightmapGI::set_generate_probes(GenerateProbes p_generate_probes) {
	gen_probes = p_generate_probes;
}

LightmapGI::GenerateProbes LightmapGI::get_generate_probes() const {
	return gen_probes;
}

void LightmapGI::set_camera_attributes(const Ref<CameraAttributes> &p_camera_attributes) {
	camera_attributes = p_camera_attributes;
}

Ref<CameraAttributes> LightmapGI::get_camera_attributes() const {
	return camera_attributes;
}

void LightmapGI::set_shadows_black_point(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_black_point[0] = CLAMP(p_value, 0.0f, adjustments.tonal_white_point[0] - 0.001f);
	_update_color_adjustments();
}

float LightmapGI::get_shadows_black_point() const {
	return adjustments.tonal_black_point[0];
}

void LightmapGI::set_shadows_white_point(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_white_point[0] = CLAMP(p_value, adjustments.tonal_black_point[0] + 0.001f, 1.0f);
	_update_color_adjustments();
}

float LightmapGI::get_shadows_white_point() const {
	return adjustments.tonal_white_point[0];
}

void LightmapGI::set_shadows_gamma(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_gamma[0] = CLAMP(p_value, 0.05f, 4.0f);
	_update_color_adjustments();
}

float LightmapGI::get_shadows_gamma() const {
	return adjustments.tonal_gamma[0];
}

void LightmapGI::set_shadows_saturation(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value) || p_value < 0.0f || p_value > 4.0f);
	if (adjustments.tonal_saturation[0] == p_value) {
		return;
	}
	adjustments.tonal_saturation[0] = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_shadows_saturation() const {
	return adjustments.tonal_saturation[0];
}

void LightmapGI::set_shadows_contrast(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value) || p_value < 0.0f || p_value > 4.0f);
	if (adjustments.tonal_contrast[0] == p_value) {
		return;
	}
	adjustments.tonal_contrast[0] = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_shadows_contrast() const {
	return adjustments.tonal_contrast[0];
}

void LightmapGI::set_midtones_black_point(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_black_point[1] = CLAMP(p_value, 0.0f, adjustments.tonal_white_point[1] - 0.001f);
	_update_color_adjustments();
}

float LightmapGI::get_midtones_black_point() const {
	return adjustments.tonal_black_point[1];
}

void LightmapGI::set_midtones_white_point(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_white_point[1] = CLAMP(p_value, adjustments.tonal_black_point[1] + 0.001f, 1.0f);
	_update_color_adjustments();
}

float LightmapGI::get_midtones_white_point() const {
	return adjustments.tonal_white_point[1];
}

void LightmapGI::set_midtones_gamma(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_gamma[1] = CLAMP(p_value, 0.05f, 4.0f);
	_update_color_adjustments();
}

float LightmapGI::get_midtones_gamma() const {
	return adjustments.tonal_gamma[1];
}

void LightmapGI::set_midtones_saturation(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value) || p_value < 0.0f || p_value > 4.0f);
	if (adjustments.tonal_saturation[1] == p_value) {
		return;
	}
	adjustments.tonal_saturation[1] = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_midtones_saturation() const {
	return adjustments.tonal_saturation[1];
}

void LightmapGI::set_midtones_contrast(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value) || p_value < 0.0f || p_value > 4.0f);
	if (adjustments.tonal_contrast[1] == p_value) {
		return;
	}
	adjustments.tonal_contrast[1] = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_midtones_contrast() const {
	return adjustments.tonal_contrast[1];
}

void LightmapGI::set_highlights_black_point(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_black_point[2] = CLAMP(p_value, 0.0f, adjustments.tonal_white_point[2] - 0.001f);
	_update_color_adjustments();
}

float LightmapGI::get_highlights_black_point() const {
	return adjustments.tonal_black_point[2];
}

void LightmapGI::set_highlights_white_point(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_white_point[2] = CLAMP(p_value, adjustments.tonal_black_point[2] + 0.001f, 1.0f);
	_update_color_adjustments();
}

float LightmapGI::get_highlights_white_point() const {
	return adjustments.tonal_white_point[2];
}

void LightmapGI::set_highlights_gamma(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	adjustments.tonal_gamma[2] = CLAMP(p_value, 0.05f, 4.0f);
	_update_color_adjustments();
}

float LightmapGI::get_highlights_gamma() const {
	return adjustments.tonal_gamma[2];
}

void LightmapGI::set_highlights_saturation(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value) || p_value < 0.0f || p_value > 4.0f);
	if (adjustments.tonal_saturation[2] == p_value) {
		return;
	}
	adjustments.tonal_saturation[2] = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_highlights_saturation() const {
	return adjustments.tonal_saturation[2];
}

void LightmapGI::set_highlights_contrast(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value) || p_value < 0.0f || p_value > 4.0f);
	if (adjustments.tonal_contrast[2] == p_value) {
		return;
	}
	adjustments.tonal_contrast[2] = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_highlights_contrast() const {
	return adjustments.tonal_contrast[2];
}

void LightmapGI::_set_tonal_range(int p_index, float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	const Color previous = adjustments.tonal_ranges;
	const float minimum[4] = { 0.0f, 0.0001f, 0.0001f, 0.0002f };
	const float maximum[4] = { 0.9998f, 0.9999f, 0.9999f, 1.0f };
	const float gap[3] = { 0.0001f, 0.0f, 0.0001f };
	adjustments.tonal_ranges[p_index] = CLAMP(p_value, minimum[p_index], maximum[p_index]);
	// Move adjacent boundaries when necessary, keeping both transitions ordered.
	// Independent setter limits also allow valid ranges to round-trip during scene loading.
	for (int i = p_index - 1; i >= 0; i--) {
		adjustments.tonal_ranges[i] = MIN(adjustments.tonal_ranges[i], adjustments.tonal_ranges[i + 1] - gap[i]);
	}
	for (int i = p_index + 1; i < 4; i++) {
		adjustments.tonal_ranges[i] = MAX(adjustments.tonal_ranges[i], adjustments.tonal_ranges[i - 1] + gap[i - 1]);
	}
	if (previous == adjustments.tonal_ranges) {
		return;
	}
	_update_color_adjustments();
}

void LightmapGI::set_tonal_midtones_start(float p_value) {
	_set_tonal_range(0, p_value);
}

float LightmapGI::get_tonal_midtones_start() const {
	return adjustments.tonal_ranges[0];
}

void LightmapGI::set_tonal_shadows_end(float p_value) {
	_set_tonal_range(1, p_value);
}

float LightmapGI::get_tonal_shadows_end() const {
	return adjustments.tonal_ranges[1];
}

void LightmapGI::set_tonal_highlights_start(float p_value) {
	_set_tonal_range(2, p_value);
}

float LightmapGI::get_tonal_highlights_start() const {
	return adjustments.tonal_ranges[2];
}

void LightmapGI::set_tonal_midtones_end(float p_value) {
	_set_tonal_range(3, p_value);
}

float LightmapGI::get_tonal_midtones_end() const {
	return adjustments.tonal_ranges[3];
}

void LightmapGI::set_shadows_tint(const Color &p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value.r) || !Math::is_finite(p_value.g) || !Math::is_finite(p_value.b) || p_value.r < 0.0f || p_value.g < 0.0f || p_value.b < 0.0f);
	if (adjustments.shadows_tint == p_value) {
		return;
	}
	adjustments.shadows_tint = p_value;
	_update_color_adjustments();
}

Color LightmapGI::get_shadows_tint() const {
	return adjustments.shadows_tint;
}

void LightmapGI::set_midtones_tint(const Color &p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value.r) || !Math::is_finite(p_value.g) || !Math::is_finite(p_value.b) || p_value.r < 0.0f || p_value.g < 0.0f || p_value.b < 0.0f);
	if (adjustments.midtones_tint == p_value) {
		return;
	}
	adjustments.midtones_tint = p_value;
	_update_color_adjustments();
}

Color LightmapGI::get_midtones_tint() const {
	return adjustments.midtones_tint;
}

void LightmapGI::set_highlights_tint(const Color &p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value.r) || !Math::is_finite(p_value.g) || !Math::is_finite(p_value.b) || p_value.r < 0.0f || p_value.g < 0.0f || p_value.b < 0.0f);
	if (adjustments.highlights_tint == p_value) {
		return;
	}
	adjustments.highlights_tint = p_value;
	_update_color_adjustments();
}

Color LightmapGI::get_highlights_tint() const {
	return adjustments.highlights_tint;
}

void LightmapGI::set_debug_mode(DebugMode p_value) {
	ERR_FAIL_COND(p_value < DEBUG_DISABLED || p_value > DEBUG_HIGHLIGHTS);
	if (adjustments.debug_mode == p_value) {
		return;
	}
	adjustments.debug_mode = p_value;
	_update_color_adjustments();
}

LightmapGI::DebugMode LightmapGI::get_debug_mode() const {
	return (DebugMode)adjustments.debug_mode;
}

void LightmapGI::_update_color_adjustments() {
	if (light_data.is_null()) {
		return;
	}
	const RID lightmap = light_data->get_rid();
	RS::get_singleton()->lightmap_set_adjustments(lightmap, adjustments.energy, adjustments.tint, adjustments.saturation, adjustments.contrast, adjustments.shadows, adjustments.midtones, adjustments.highlights, 1.0f);
	RS::get_singleton()->lightmap_set_tonal_settings(lightmap, adjustments.tonal_ranges, adjustments.shadows_tint, adjustments.midtones_tint, adjustments.highlights_tint, adjustments.tonal_saturation, adjustments.tonal_contrast, adjustments.debug_mode);
	RS::get_singleton()->lightmap_set_tonal_levels(lightmap, adjustments.tonal_black_point, adjustments.tonal_white_point, adjustments.tonal_gamma);
	RS::get_singleton()->lightmap_set_adjustments_enabled(lightmap, adjustments.enabled);
}

void LightmapGI::set_adjustments_enabled(bool p_enabled) {
	if (adjustments.enabled == p_enabled) {
		return;
	}
	adjustments.enabled = p_enabled;
	_update_color_adjustments();
}

bool LightmapGI::is_adjustments_enabled() const {
	return adjustments.enabled;
}

void LightmapGI::set_energy(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < 0.0f);
	if (adjustments.energy == p_value) {
		return;
	}
	adjustments.energy = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_energy() const {
	return adjustments.energy;
}

void LightmapGI::set_tint(const Color &p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value.r) || !Math::is_finite(p_value.g) || !Math::is_finite(p_value.b) || !Math::is_finite(p_value.a) || p_value.r < 0.0f || p_value.g < 0.0f || p_value.b < 0.0f);
	if (adjustments.tint == p_value) {
		return;
	}
	adjustments.tint = p_value;
	_update_color_adjustments();
}

Color LightmapGI::get_tint() const {
	return adjustments.tint;
}

void LightmapGI::set_saturation(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < 0.0f);
	if (adjustments.saturation == p_value) {
		return;
	}
	adjustments.saturation = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_saturation() const {
	return adjustments.saturation;
}

void LightmapGI::set_contrast(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < 0.0f || p_value > 4.0f);
	if (adjustments.contrast == p_value) {
		return;
	}
	adjustments.contrast = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_contrast() const {
	return adjustments.contrast;
}

void LightmapGI::set_shadows(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < -4.0f || p_value > 4.0f);
	if (adjustments.shadows == p_value) {
		return;
	}
	adjustments.shadows = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_shadows() const {
	return adjustments.shadows;
}

void LightmapGI::set_midtones(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < -4.0f || p_value > 4.0f);
	if (adjustments.midtones == p_value) {
		return;
	}
	adjustments.midtones = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_midtones() const {
	return adjustments.midtones;
}

void LightmapGI::set_highlights(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < -4.0f || p_value > 4.0f);
	if (adjustments.highlights == p_value) {
		return;
	}
	adjustments.highlights = p_value;
	_update_color_adjustments();
}

float LightmapGI::get_highlights() const {
	return adjustments.highlights;
}

void LightmapGI::set_directionality_strength(float p_value) {
	ERR_FAIL_COND(!Math::is_finite(p_value));
	ERR_FAIL_COND(p_value < 0.0f || p_value > 4.0f);
	if (adjustments.directionality_strength == p_value) {
		return;
	}
	adjustments.directionality_strength = p_value;
}

float LightmapGI::get_directionality_strength() const {
	return adjustments.directionality_strength;
}

float LightmapGI::get_specular_intensity() const {
	return specular_intensity;
}

void LightmapGI::set_specular_intensity(float p_strength) {
	specular_intensity = p_strength;

	if (light_data.is_valid()) {
		light_data->update_specular_intensity(p_strength);
	}
}

PackedStringArray LightmapGI::get_configuration_warnings() const {
	PackedStringArray warnings = VisualInstance3D::get_configuration_warnings();

#ifdef MODULE_LIGHTMAPPER_RD_ENABLED
	if (!DisplayServer::get_singleton()->can_create_rendering_device()) {
		warnings.push_back(vformat(RTR("Lightmaps can only be baked from a GPU that supports the RenderingDevice backends.\nYour GPU (%s) does not support RenderingDevice, as it does not support Vulkan, Direct3D 12, or Metal.\nLightmap baking will not be available on this device, although rendering existing baked lightmaps will work."), RenderingServer::get_singleton()->get_video_adapter_name()));
		return warnings;
	}

	if (shadowmask_mode != LightmapGIData::SHADOWMASK_MODE_NONE && light_data.is_valid() && !light_data->has_shadowmask_textures()) {
		warnings.push_back(RTR("The lightmap has no baked shadowmask textures. Please rebake with the Shadowmask Mode set to anything other than None."));
	}

#elif defined(ANDROID_ENABLED) || defined(APPLE_EMBEDDED_ENABLED)
	warnings.push_back(vformat(RTR("Lightmaps cannot be baked on %s. Rendering existing baked lightmaps will still work."), OS::get_singleton()->get_name()));
#else
	warnings.push_back(RTR("Lightmaps cannot be baked, as the `lightmapper_rd` module was disabled at compile-time. Rendering existing baked lightmaps will still work."));
#endif

	return warnings;
}

void LightmapGI::_validate_property(PropertyInfo &p_property) const {
	if (!Engine::get_singleton()->is_editor_hint()) {
		return;
	}
	if (p_property.name == "supersampling_factor") {
		if (!supersampling_enabled) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	} else if (p_property.name == "environment_custom_sky") {
		if (environment_mode != ENVIRONMENT_MODE_CUSTOM_SKY) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	} else if (p_property.name == "environment_custom_color") {
		if (environment_mode != ENVIRONMENT_MODE_CUSTOM_COLOR) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	} else if (p_property.name == "environment_custom_energy") {
		if (environment_mode != ENVIRONMENT_MODE_CUSTOM_COLOR && environment_mode != ENVIRONMENT_MODE_CUSTOM_SKY) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	} else if (p_property.name == "denoiser_strength") {
		if (!use_denoiser) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	} else if (p_property.name == "denoiser_range") {
		if (!use_denoiser) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	} else if (p_property.name == "ao_distance" || p_property.name == "ao_strength" || p_property.name == "ao_light_affect" || p_property.name == "ao_samples") {
		if (!bake_ao) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	}
	if (p_property.name == "specular_intensity") {
		if (!directional) {
			p_property.usage = PROPERTY_USAGE_NO_EDITOR;
		}
	}
}

void LightmapGI::_bind_methods() {
	ClassDB::bind_method(D_METHOD("set_light_data", "data"), &LightmapGI::set_light_data);
	ClassDB::bind_method(D_METHOD("get_light_data"), &LightmapGI::get_light_data);

	ClassDB::bind_method(D_METHOD("set_bake_quality", "bake_quality"), &LightmapGI::set_bake_quality);
	ClassDB::bind_method(D_METHOD("get_bake_quality"), &LightmapGI::get_bake_quality);

	ClassDB::bind_method(D_METHOD("set_bounces", "bounces"), &LightmapGI::set_bounces);
	ClassDB::bind_method(D_METHOD("get_bounces"), &LightmapGI::get_bounces);

	ClassDB::bind_method(D_METHOD("set_bounce_indirect_energy", "bounce_indirect_energy"), &LightmapGI::set_bounce_indirect_energy);
	ClassDB::bind_method(D_METHOD("get_bounce_indirect_energy"), &LightmapGI::get_bounce_indirect_energy);

	ClassDB::bind_method(D_METHOD("set_generate_probes", "subdivision"), &LightmapGI::set_generate_probes);
	ClassDB::bind_method(D_METHOD("get_generate_probes"), &LightmapGI::get_generate_probes);

	ClassDB::bind_method(D_METHOD("set_bias", "bias"), &LightmapGI::set_bias);
	ClassDB::bind_method(D_METHOD("get_bias"), &LightmapGI::get_bias);
	ClassDB::bind_method(D_METHOD("set_bake_ao", "enable"), &LightmapGI::set_bake_ao);
	ClassDB::bind_method(D_METHOD("is_baking_ao"), &LightmapGI::is_baking_ao);
	ClassDB::bind_method(D_METHOD("set_ao_distance", "distance"), &LightmapGI::set_ao_distance);
	ClassDB::bind_method(D_METHOD("get_ao_distance"), &LightmapGI::get_ao_distance);
	ClassDB::bind_method(D_METHOD("set_ao_strength", "strength"), &LightmapGI::set_ao_strength);
	ClassDB::bind_method(D_METHOD("get_ao_strength"), &LightmapGI::get_ao_strength);
	ClassDB::bind_method(D_METHOD("set_ao_light_affect", "light_affect"), &LightmapGI::set_ao_light_affect);
	ClassDB::bind_method(D_METHOD("get_ao_light_affect"), &LightmapGI::get_ao_light_affect);
	ClassDB::bind_method(D_METHOD("set_ao_samples", "samples"), &LightmapGI::set_ao_samples);
	ClassDB::bind_method(D_METHOD("get_ao_samples"), &LightmapGI::get_ao_samples);

	ClassDB::bind_method(D_METHOD("set_environment_mode", "mode"), &LightmapGI::set_environment_mode);
	ClassDB::bind_method(D_METHOD("get_environment_mode"), &LightmapGI::get_environment_mode);

	ClassDB::bind_method(D_METHOD("set_environment_custom_sky", "sky"), &LightmapGI::set_environment_custom_sky);
	ClassDB::bind_method(D_METHOD("get_environment_custom_sky"), &LightmapGI::get_environment_custom_sky);

	ClassDB::bind_method(D_METHOD("set_environment_custom_color", "color"), &LightmapGI::set_environment_custom_color);
	ClassDB::bind_method(D_METHOD("get_environment_custom_color"), &LightmapGI::get_environment_custom_color);

	ClassDB::bind_method(D_METHOD("set_environment_custom_energy", "energy"), &LightmapGI::set_environment_custom_energy);
	ClassDB::bind_method(D_METHOD("get_environment_custom_energy"), &LightmapGI::get_environment_custom_energy);

	ClassDB::bind_method(D_METHOD("set_texel_scale", "texel_scale"), &LightmapGI::set_texel_scale);
	ClassDB::bind_method(D_METHOD("get_texel_scale"), &LightmapGI::get_texel_scale);

	ClassDB::bind_method(D_METHOD("set_max_texture_size", "max_texture_size"), &LightmapGI::set_max_texture_size);
	ClassDB::bind_method(D_METHOD("get_max_texture_size"), &LightmapGI::get_max_texture_size);

	ClassDB::bind_method(D_METHOD("set_supersampling_enabled", "enable"), &LightmapGI::set_supersampling_enabled);
	ClassDB::bind_method(D_METHOD("is_supersampling_enabled"), &LightmapGI::is_supersampling_enabled);

	ClassDB::bind_method(D_METHOD("set_supersampling_factor", "factor"), &LightmapGI::set_supersampling_factor);
	ClassDB::bind_method(D_METHOD("get_supersampling_factor"), &LightmapGI::get_supersampling_factor);

	ClassDB::bind_method(D_METHOD("set_use_denoiser", "use_denoiser"), &LightmapGI::set_use_denoiser);
	ClassDB::bind_method(D_METHOD("is_using_denoiser"), &LightmapGI::is_using_denoiser);

	ClassDB::bind_method(D_METHOD("set_denoiser_strength", "denoiser_strength"), &LightmapGI::set_denoiser_strength);
	ClassDB::bind_method(D_METHOD("get_denoiser_strength"), &LightmapGI::get_denoiser_strength);

	ClassDB::bind_method(D_METHOD("set_denoiser_range", "denoiser_range"), &LightmapGI::set_denoiser_range);
	ClassDB::bind_method(D_METHOD("get_denoiser_range"), &LightmapGI::get_denoiser_range);

	ClassDB::bind_method(D_METHOD("set_interior", "enable"), &LightmapGI::set_interior);
	ClassDB::bind_method(D_METHOD("is_interior"), &LightmapGI::is_interior);

	ClassDB::bind_method(D_METHOD("set_directional", "directional"), &LightmapGI::set_directional);
	ClassDB::bind_method(D_METHOD("is_directional"), &LightmapGI::is_directional);

	ClassDB::bind_method(D_METHOD("set_shadowmask_mode", "mode"), &LightmapGI::set_shadowmask_mode);
	ClassDB::bind_method(D_METHOD("get_shadowmask_mode"), &LightmapGI::get_shadowmask_mode);

	ClassDB::bind_method(D_METHOD("set_use_texture_for_bounces", "use_texture_for_bounces"), &LightmapGI::set_use_texture_for_bounces);
	ClassDB::bind_method(D_METHOD("is_using_texture_for_bounces"), &LightmapGI::is_using_texture_for_bounces);

	ClassDB::bind_method(D_METHOD("set_camera_attributes", "camera_attributes"), &LightmapGI::set_camera_attributes);
	ClassDB::bind_method(D_METHOD("get_camera_attributes"), &LightmapGI::get_camera_attributes);

	ClassDB::bind_method(D_METHOD("set_specular_intensity", "specular_intensity"), &LightmapGI::set_specular_intensity);
	ClassDB::bind_method(D_METHOD("get_specular_intensity"), &LightmapGI::get_specular_intensity);

	//	ClassDB::bind_method(D_METHOD("bake", "from_node"), &LightmapGI::bake, DEFVAL(Variant()));

	ClassDB::bind_method(D_METHOD("set_energy", "value"), &LightmapGI::set_energy);
	ClassDB::bind_method(D_METHOD("get_energy"), &LightmapGI::get_energy);
	ClassDB::bind_method(D_METHOD("set_tint", "value"), &LightmapGI::set_tint);
	ClassDB::bind_method(D_METHOD("get_tint"), &LightmapGI::get_tint);
	ClassDB::bind_method(D_METHOD("set_saturation", "value"), &LightmapGI::set_saturation);
	ClassDB::bind_method(D_METHOD("get_saturation"), &LightmapGI::get_saturation);
	ClassDB::bind_method(D_METHOD("set_contrast", "value"), &LightmapGI::set_contrast);
	ClassDB::bind_method(D_METHOD("get_contrast"), &LightmapGI::get_contrast);
	ClassDB::bind_method(D_METHOD("set_shadows", "value"), &LightmapGI::set_shadows);
	ClassDB::bind_method(D_METHOD("get_shadows"), &LightmapGI::get_shadows);
	ClassDB::bind_method(D_METHOD("set_midtones", "value"), &LightmapGI::set_midtones);
	ClassDB::bind_method(D_METHOD("get_midtones"), &LightmapGI::get_midtones);
	ClassDB::bind_method(D_METHOD("set_highlights", "value"), &LightmapGI::set_highlights);
	ClassDB::bind_method(D_METHOD("get_highlights"), &LightmapGI::get_highlights);
	ClassDB::bind_method(D_METHOD("set_directionality_strength", "value"), &LightmapGI::set_directionality_strength);
	ClassDB::bind_method(D_METHOD("get_directionality_strength"), &LightmapGI::get_directionality_strength);

	ClassDB::bind_method(D_METHOD("set_shadows_tint", "value"), &LightmapGI::set_shadows_tint);
	ClassDB::bind_method(D_METHOD("get_shadows_tint"), &LightmapGI::get_shadows_tint);
	ClassDB::bind_method(D_METHOD("set_midtones_tint", "value"), &LightmapGI::set_midtones_tint);
	ClassDB::bind_method(D_METHOD("get_midtones_tint"), &LightmapGI::get_midtones_tint);
	ClassDB::bind_method(D_METHOD("set_highlights_tint", "value"), &LightmapGI::set_highlights_tint);
	ClassDB::bind_method(D_METHOD("get_highlights_tint"), &LightmapGI::get_highlights_tint);
	ClassDB::bind_method(D_METHOD("set_debug_mode", "value"), &LightmapGI::set_debug_mode);
	ClassDB::bind_method(D_METHOD("get_debug_mode"), &LightmapGI::get_debug_mode);
	BIND_ENUM_CONSTANT(DEBUG_DISABLED);
	BIND_ENUM_CONSTANT(DEBUG_SHADOWS);
	BIND_ENUM_CONSTANT(DEBUG_MIDDLETONES);
	BIND_ENUM_CONSTANT(DEBUG_HIGHLIGHTS);

	ClassDB::bind_method(D_METHOD("set_shadows_saturation", "value"), &LightmapGI::set_shadows_saturation);
	ClassDB::bind_method(D_METHOD("set_shadows_gamma", "value"), &LightmapGI::set_shadows_gamma);
	ClassDB::bind_method(D_METHOD("get_shadows_gamma"), &LightmapGI::get_shadows_gamma);
	ClassDB::bind_method(D_METHOD("set_shadows_white_point", "value"), &LightmapGI::set_shadows_white_point);
	ClassDB::bind_method(D_METHOD("get_shadows_white_point"), &LightmapGI::get_shadows_white_point);
	ClassDB::bind_method(D_METHOD("set_shadows_black_point", "value"), &LightmapGI::set_shadows_black_point);
	ClassDB::bind_method(D_METHOD("get_shadows_black_point"), &LightmapGI::get_shadows_black_point);
	ClassDB::bind_method(D_METHOD("get_shadows_saturation"), &LightmapGI::get_shadows_saturation);
	ClassDB::bind_method(D_METHOD("set_shadows_contrast", "value"), &LightmapGI::set_shadows_contrast);
	ClassDB::bind_method(D_METHOD("get_shadows_contrast"), &LightmapGI::get_shadows_contrast);
	ClassDB::bind_method(D_METHOD("set_midtones_saturation", "value"), &LightmapGI::set_midtones_saturation);
	ClassDB::bind_method(D_METHOD("set_midtones_gamma", "value"), &LightmapGI::set_midtones_gamma);
	ClassDB::bind_method(D_METHOD("get_midtones_gamma"), &LightmapGI::get_midtones_gamma);
	ClassDB::bind_method(D_METHOD("set_midtones_white_point", "value"), &LightmapGI::set_midtones_white_point);
	ClassDB::bind_method(D_METHOD("get_midtones_white_point"), &LightmapGI::get_midtones_white_point);
	ClassDB::bind_method(D_METHOD("set_midtones_black_point", "value"), &LightmapGI::set_midtones_black_point);
	ClassDB::bind_method(D_METHOD("get_midtones_black_point"), &LightmapGI::get_midtones_black_point);
	ClassDB::bind_method(D_METHOD("get_midtones_saturation"), &LightmapGI::get_midtones_saturation);
	ClassDB::bind_method(D_METHOD("set_midtones_contrast", "value"), &LightmapGI::set_midtones_contrast);
	ClassDB::bind_method(D_METHOD("get_midtones_contrast"), &LightmapGI::get_midtones_contrast);
	ClassDB::bind_method(D_METHOD("set_highlights_saturation", "value"), &LightmapGI::set_highlights_saturation);
	ClassDB::bind_method(D_METHOD("set_highlights_gamma", "value"), &LightmapGI::set_highlights_gamma);
	ClassDB::bind_method(D_METHOD("get_highlights_gamma"), &LightmapGI::get_highlights_gamma);
	ClassDB::bind_method(D_METHOD("set_highlights_white_point", "value"), &LightmapGI::set_highlights_white_point);
	ClassDB::bind_method(D_METHOD("get_highlights_white_point"), &LightmapGI::get_highlights_white_point);
	ClassDB::bind_method(D_METHOD("set_highlights_black_point", "value"), &LightmapGI::set_highlights_black_point);
	ClassDB::bind_method(D_METHOD("get_highlights_black_point"), &LightmapGI::get_highlights_black_point);
	ClassDB::bind_method(D_METHOD("get_highlights_saturation"), &LightmapGI::get_highlights_saturation);
	ClassDB::bind_method(D_METHOD("set_highlights_contrast", "value"), &LightmapGI::set_highlights_contrast);
	ClassDB::bind_method(D_METHOD("get_highlights_contrast"), &LightmapGI::get_highlights_contrast);

	ClassDB::bind_method(D_METHOD("set_tonal_midtones_start", "value"), &LightmapGI::set_tonal_midtones_start);
	ClassDB::bind_method(D_METHOD("get_tonal_midtones_start"), &LightmapGI::get_tonal_midtones_start);
	ClassDB::bind_method(D_METHOD("set_tonal_shadows_end", "value"), &LightmapGI::set_tonal_shadows_end);
	ClassDB::bind_method(D_METHOD("get_tonal_shadows_end"), &LightmapGI::get_tonal_shadows_end);
	ClassDB::bind_method(D_METHOD("set_tonal_highlights_start", "value"), &LightmapGI::set_tonal_highlights_start);
	ClassDB::bind_method(D_METHOD("get_tonal_highlights_start"), &LightmapGI::get_tonal_highlights_start);
	ClassDB::bind_method(D_METHOD("set_tonal_midtones_end", "value"), &LightmapGI::set_tonal_midtones_end);
	ClassDB::bind_method(D_METHOD("get_tonal_midtones_end"), &LightmapGI::get_tonal_midtones_end);

	ClassDB::bind_method(D_METHOD("set_adjustments_enabled", "enabled"), &LightmapGI::set_adjustments_enabled);
	ClassDB::bind_method(D_METHOD("is_adjustments_enabled"), &LightmapGI::is_adjustments_enabled);

	ADD_GROUP("Adjustments", "");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "adjustments_enabled"), "set_adjustments_enabled", "is_adjustments_enabled");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "energy", PROPERTY_HINT_RANGE, "0,4,0.01,or_greater"), "set_energy", "get_energy");
	ADD_PROPERTY(PropertyInfo(Variant::COLOR, "tint", PROPERTY_HINT_COLOR_NO_ALPHA), "set_tint", "get_tint");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "saturation", PROPERTY_HINT_RANGE, "0,4,0.01,or_greater"), "set_saturation", "get_saturation");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "contrast", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_contrast", "get_contrast");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "directionality_strength", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_directionality_strength", "get_directionality_strength");

	ADD_PROPERTY(PropertyInfo(Variant::INT, "debug_mode", PROPERTY_HINT_ENUM, "Disabled,Shadows,Middletones,Highlights"), "set_debug_mode", "get_debug_mode");

	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows", PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:EV", PROPERTY_USAGE_STORAGE), "set_shadows", "get_shadows");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones", PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:EV", PROPERTY_USAGE_STORAGE), "set_midtones", "get_midtones");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights", PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:EV", PROPERTY_USAGE_STORAGE), "set_highlights", "get_highlights");
	ADD_SUBGROUP("Tonal Ranges", "tonal_");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tonal_midtones_start", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_tonal_midtones_start", "get_tonal_midtones_start");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tonal_shadows_end", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_tonal_shadows_end", "get_tonal_shadows_end");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tonal_highlights_start", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_tonal_highlights_start", "get_tonal_highlights_start");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "tonal_midtones_end", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_tonal_midtones_end", "get_tonal_midtones_end");
	ADD_SUBGROUP("Shadows", "shadows_");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows_exposure", PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:EV", PROPERTY_USAGE_EDITOR), "set_shadows", "get_shadows");
	ADD_PROPERTY(PropertyInfo(Variant::COLOR, "shadows_tint", PROPERTY_HINT_COLOR_NO_ALPHA), "set_shadows_tint", "get_shadows_tint");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows_saturation", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_shadows_saturation", "get_shadows_saturation");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows_contrast", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_shadows_contrast", "get_shadows_contrast");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows_black_point", PROPERTY_HINT_RANGE, "0,0.1,0.0001,or_greater"), "set_shadows_black_point", "get_shadows_black_point");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows_white_point", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_shadows_white_point", "get_shadows_white_point");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "shadows_gamma", PROPERTY_HINT_RANGE, "0.05,4,0.01"), "set_shadows_gamma", "get_shadows_gamma");
	ADD_SUBGROUP("Midtones", "midtones_");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones_exposure", PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:EV", PROPERTY_USAGE_EDITOR), "set_midtones", "get_midtones");
	ADD_PROPERTY(PropertyInfo(Variant::COLOR, "midtones_tint", PROPERTY_HINT_COLOR_NO_ALPHA), "set_midtones_tint", "get_midtones_tint");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones_saturation", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_midtones_saturation", "get_midtones_saturation");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones_contrast", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_midtones_contrast", "get_midtones_contrast");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones_black_point", PROPERTY_HINT_RANGE, "0,0.1,0.0001,or_greater"), "set_midtones_black_point", "get_midtones_black_point");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones_white_point", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_midtones_white_point", "get_midtones_white_point");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "midtones_gamma", PROPERTY_HINT_RANGE, "0.05,4,0.01"), "set_midtones_gamma", "get_midtones_gamma");
	ADD_SUBGROUP("Highlights", "highlights_");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights_exposure", PROPERTY_HINT_RANGE, "-4,4,0.01,suffix:EV", PROPERTY_USAGE_EDITOR), "set_highlights", "get_highlights");
	ADD_PROPERTY(PropertyInfo(Variant::COLOR, "highlights_tint", PROPERTY_HINT_COLOR_NO_ALPHA), "set_highlights_tint", "get_highlights_tint");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights_saturation", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_highlights_saturation", "get_highlights_saturation");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights_contrast", PROPERTY_HINT_RANGE, "0,4,0.01"), "set_highlights_contrast", "get_highlights_contrast");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights_black_point", PROPERTY_HINT_RANGE, "0,0.1,0.0001,or_greater"), "set_highlights_black_point", "get_highlights_black_point");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights_white_point", PROPERTY_HINT_RANGE, "0,1,0.001"), "set_highlights_white_point", "get_highlights_white_point");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "highlights_gamma", PROPERTY_HINT_RANGE, "0.05,4,0.01"), "set_highlights_gamma", "get_highlights_gamma");

	ADD_GROUP("Tweaks", "");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "quality", PROPERTY_HINT_ENUM, "Low,Medium,High,Ultra"), "set_bake_quality", "get_bake_quality");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "supersampling"), "set_supersampling_enabled", "is_supersampling_enabled");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "supersampling_factor", PROPERTY_HINT_RANGE, "1,8,1"), "set_supersampling_factor", "get_supersampling_factor");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "bounces", PROPERTY_HINT_RANGE, "0,6,1,or_greater"), "set_bounces", "get_bounces");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "bounce_indirect_energy", PROPERTY_HINT_RANGE, "0,2,0.01"), "set_bounce_indirect_energy", "get_bounce_indirect_energy");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "directional"), "set_directional", "is_directional");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "specular_intensity", PROPERTY_HINT_RANGE, "0,10,0.01"), "set_specular_intensity", "get_specular_intensity");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "shadowmask_mode", PROPERTY_HINT_ENUM, "None,Replace,Overlay"), "set_shadowmask_mode", "get_shadowmask_mode");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "use_texture_for_bounces"), "set_use_texture_for_bounces", "is_using_texture_for_bounces");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "interior"), "set_interior", "is_interior");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "use_denoiser"), "set_use_denoiser", "is_using_denoiser");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "denoiser_strength", PROPERTY_HINT_RANGE, "0.001,0.2,0.001,or_greater"), "set_denoiser_strength", "get_denoiser_strength");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "denoiser_range", PROPERTY_HINT_RANGE, "1,20"), "set_denoiser_range", "get_denoiser_range");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "bias", PROPERTY_HINT_RANGE, "0.00001,0.1,0.00001,or_greater"), "set_bias", "get_bias");
	ADD_PROPERTY(PropertyInfo(Variant::BOOL, "bake_ao"), "set_bake_ao", "is_baking_ao");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "ao_distance", PROPERTY_HINT_RANGE, "0.01,100.0,0.01,or_greater,suffix:m"), "set_ao_distance", "get_ao_distance");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "ao_strength", PROPERTY_HINT_RANGE, "0,4,0.01,or_greater"), "set_ao_strength", "get_ao_strength");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "ao_light_affect", PROPERTY_HINT_RANGE, "0,1,0.01"), "set_ao_light_affect", "get_ao_light_affect");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "ao_samples", PROPERTY_HINT_RANGE, "1,1024,1"), "set_ao_samples", "get_ao_samples");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "texel_scale", PROPERTY_HINT_RANGE, "0.01,100.0,0.01"), "set_texel_scale", "get_texel_scale");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "max_texture_size", PROPERTY_HINT_RANGE, "2048,16384,1"), "set_max_texture_size", "get_max_texture_size");
	ADD_GROUP("Environment", "environment_");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "environment_mode", PROPERTY_HINT_ENUM, "Disabled,Scene,Custom Sky,Custom Color"), "set_environment_mode", "get_environment_mode");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "environment_custom_sky", PROPERTY_HINT_RESOURCE_TYPE, Sky::get_class_static()), "set_environment_custom_sky", "get_environment_custom_sky");
	ADD_PROPERTY(PropertyInfo(Variant::COLOR, "environment_custom_color", PROPERTY_HINT_COLOR_NO_ALPHA), "set_environment_custom_color", "get_environment_custom_color");
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "environment_custom_energy", PROPERTY_HINT_RANGE, "0,64,0.01"), "set_environment_custom_energy", "get_environment_custom_energy");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "camera_attributes", PROPERTY_HINT_RESOURCE_TYPE, "CameraAttributesPractical,CameraAttributesPhysical"), "set_camera_attributes", "get_camera_attributes");

	ADD_GROUP("Gen Probes", "generate_probes_");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "generate_probes_subdiv", PROPERTY_HINT_ENUM, "Disabled,4,8,16,32"), "set_generate_probes", "get_generate_probes");
	ADD_GROUP("Data", "");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "light_data", PROPERTY_HINT_RESOURCE_TYPE, LightmapGIData::get_class_static()), "set_light_data", "get_light_data");

	BIND_ENUM_CONSTANT(BAKE_QUALITY_LOW);
	BIND_ENUM_CONSTANT(BAKE_QUALITY_MEDIUM);
	BIND_ENUM_CONSTANT(BAKE_QUALITY_HIGH);
	BIND_ENUM_CONSTANT(BAKE_QUALITY_ULTRA);

	BIND_ENUM_CONSTANT(GENERATE_PROBES_DISABLED);
	BIND_ENUM_CONSTANT(GENERATE_PROBES_SUBDIV_4);
	BIND_ENUM_CONSTANT(GENERATE_PROBES_SUBDIV_8);
	BIND_ENUM_CONSTANT(GENERATE_PROBES_SUBDIV_16);
	BIND_ENUM_CONSTANT(GENERATE_PROBES_SUBDIV_32);

	BIND_ENUM_CONSTANT(BAKE_ERROR_OK);
	BIND_ENUM_CONSTANT(BAKE_ERROR_NO_SCENE_ROOT);
	BIND_ENUM_CONSTANT(BAKE_ERROR_FOREIGN_DATA);
	BIND_ENUM_CONSTANT(BAKE_ERROR_NO_LIGHTMAPPER);
	BIND_ENUM_CONSTANT(BAKE_ERROR_NO_SAVE_PATH);
	BIND_ENUM_CONSTANT(BAKE_ERROR_NO_MESHES);
	BIND_ENUM_CONSTANT(BAKE_ERROR_MESHES_INVALID);
	BIND_ENUM_CONSTANT(BAKE_ERROR_CANT_CREATE_IMAGE);
	BIND_ENUM_CONSTANT(BAKE_ERROR_USER_ABORTED);
	BIND_ENUM_CONSTANT(BAKE_ERROR_TEXTURE_SIZE_TOO_SMALL);
	BIND_ENUM_CONSTANT(BAKE_ERROR_LIGHTMAP_TOO_SMALL);
	BIND_ENUM_CONSTANT(BAKE_ERROR_ATLAS_TOO_SMALL);
	BIND_ENUM_CONSTANT(BAKE_ERROR_TEXTURE_EXCEEDS_DEVICE_LIMIT);

	BIND_ENUM_CONSTANT(ENVIRONMENT_MODE_DISABLED);
	BIND_ENUM_CONSTANT(ENVIRONMENT_MODE_SCENE);
	BIND_ENUM_CONSTANT(ENVIRONMENT_MODE_CUSTOM_SKY);
	BIND_ENUM_CONSTANT(ENVIRONMENT_MODE_CUSTOM_COLOR);
}

LightmapGI::LightmapGI() {
}
