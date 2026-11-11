/**************************************************************************/
/*  lightmapper_rd.cpp                                                    */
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

#include "lightmapper_rd.h"

#include "lightmap_seam.h"
#include "lm_blendseams.glsl.gen.h"
#include "lm_compute.glsl.gen.h"
#include "lm_raster.glsl.gen.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/math/dynamic_bvh.h"
#include "core/math/geometry_2d.h"
#include "core/math/geometry_3d.h"
#include "core/os/os.h"
#include "core/string/print_string.h"
#include "editor/file_system/editor_paths.h"
#include "editor/settings/editor_settings.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_device_binds.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/rendering_server_globals.h"

#if defined(VULKAN_ENABLED)
#include "drivers/vulkan/rendering_context_driver_vulkan.h"
#endif
#if defined(METAL_ENABLED)
#include "drivers/metal/rendering_context_driver_metal.h"
#endif

//uncomment this if you want to see textures from all the process saved
//#define DEBUG_TEXTURES

static uint32_t _half_to_ufloat_bits(uint16_t p_half, uint32_t p_mantissa_bits) {
	// Match make_half_float(MAX(half_to_float(value), 0)): clamp negatives
	// and NaNs, and flush subnormals, without converting each channel twice.
	const bool flush = (p_half & 0x8000u) != 0 || (p_half & 0x7c00u) == 0 || (p_half & 0x7fffu) > 0x7c00u;
	const uint32_t half = flush ? 0 : p_half;
	const uint32_t shift = 10 - p_mantissa_bits;
	// Round the half-float mantissa to nearest-even while retaining its exponent.
	return (half + ((1u << (shift - 1)) - 1u) + ((half >> shift) & 1u)) >> shift;
}

static Vector<uint8_t> _pack_r11g11b10f(const Ref<Image> &p_image) {
	Ref<Image> image = p_image;
	if (image->get_format() != Image::FORMAT_RGBAH) {
		image = p_image->duplicate();
		image->convert(Image::FORMAT_RGBAH);
	}
	const Vector<uint8_t> source = image->get_data();
	const uint16_t *source_half = reinterpret_cast<const uint16_t *>(source.ptr());
	Vector<uint8_t> packed;
	packed.resize(image->get_width() * image->get_height() * sizeof(uint32_t));
	uint32_t *destination = reinterpret_cast<uint32_t *>(packed.ptrw());
	const int64_t pixel_count = int64_t(image->get_width()) * image->get_height();
	for (int64_t i = 0; i < pixel_count; i++) {
		destination[i] = _half_to_ufloat_bits(source_half[i * 4 + 0], 6) | (_half_to_ufloat_bits(source_half[i * 4 + 1], 6) << 11) | (_half_to_ufloat_bits(source_half[i * 4 + 2], 5) << 22);
	}
	return packed;
}

static RenderingDevice *_create_lightmapper_device(RenderingContextDriver *&r_context_driver) {
	if (RenderingDevice *cached = LightmapperRD::take_cached_bake_device()) {
		cached->make_current();
		return cached;
	}
	RenderingDevice *rd = RenderingServer::get_singleton()->create_local_rendering_device();
	if (rd != nullptr) {
		LightmapperRD::remember_bake_device(rd);
		return rd;
	}

#if defined(METAL_ENABLED)
	r_context_driver = memnew(RenderingContextDriverMetal);
	rd = memnew(RenderingDevice);
#endif
#if defined(VULKAN_ENABLED)
	if (r_context_driver == nullptr) {
		r_context_driver = memnew(RenderingContextDriverVulkan);
		rd = memnew(RenderingDevice);
	}
#endif
	if (r_context_driver != nullptr && rd != nullptr) {
		Error err = r_context_driver->initialize();
		if (err == OK) {
			err = rd->initialize(r_context_driver);
		}
		if (err != OK) {
			memdelete(rd);
			memdelete(r_context_driver);
			rd = nullptr;
			r_context_driver = nullptr;
		}
	}
	return rd;
}

void LightmapperRD::add_mesh(const MeshData &p_mesh) {
	ERR_FAIL_COND(p_mesh.lightmap_size.x <= 0 || p_mesh.lightmap_size.y <= 0);
	ERR_FAIL_COND(p_mesh.points.is_empty());
	ERR_FAIL_COND(!p_mesh.alpha_scissor_threshold.is_empty() && p_mesh.alpha_scissor_threshold.size() != p_mesh.points.size() / 3);
	MeshInstance mi;
	mi.data = p_mesh;
	mesh_instances.push_back(mi);
}

void LightmapperRD::add_directional_light(const String &p_name, bool p_static, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_angular_distance, float p_shadow_blur) {
	Light l;
	l.type = LIGHT_TYPE_DIRECTIONAL;
	l.direction[0] = p_direction.x;
	l.direction[1] = p_direction.y;
	l.direction[2] = p_direction.z;
	l.color[0] = p_color.r;
	l.color[1] = p_color.g;
	l.color[2] = p_color.b;
	l.energy = p_energy;
	l.indirect_energy = p_indirect_energy;
	l.static_bake = p_static;
	l.size = Math::tan(Math::deg_to_rad(p_angular_distance));
	l.shadow_blur = p_shadow_blur;
	lights.push_back(l);

	LightMetadata md;
	md.name = p_name;
	md.type = LIGHT_TYPE_DIRECTIONAL;
	light_metadata.push_back(md);
}

void LightmapperRD::add_omni_light(const String &p_name, bool p_static, const Vector3 &p_position, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_range_fade_start, float p_size, float p_shadow_blur, const Basis &p_projector_basis, const Rect2 &p_projector_rect) {
	Light l;
	l.type = LIGHT_TYPE_OMNI;
	l.position[0] = p_position.x;
	l.position[1] = p_position.y;
	l.position[2] = p_position.z;
	l.range = p_range;
	l.attenuation = p_attenuation;
	l.range_fade_start = p_range_fade_start;
	l.color[0] = p_color.r;
	l.color[1] = p_color.g;
	l.color[2] = p_color.b;
	l.energy = p_energy;
	l.indirect_energy = p_indirect_energy;
	l.static_bake = p_static;
	l.size = p_size;
	l.shadow_blur = p_shadow_blur;
	const Vector3 projector_x = p_projector_basis.get_column(Vector3::AXIS_X).normalized();
	const Vector3 projector_y = p_projector_basis.get_column(Vector3::AXIS_Y).normalized();
	const Vector3 projector_z = p_projector_basis.get_column(Vector3::AXIS_Z).normalized();
	l.projector_x[0] = projector_x.x;
	l.projector_x[1] = projector_x.y;
	l.projector_x[2] = projector_x.z;
	l.projector_y[0] = projector_y.x;
	l.projector_y[1] = projector_y.y;
	l.projector_y[2] = projector_y.z;
	l.projector_z[0] = projector_z.x;
	l.projector_z[1] = projector_z.y;
	l.projector_z[2] = projector_z.z;
	l.projector_rect[0] = p_projector_rect.position.x;
	l.projector_rect[1] = p_projector_rect.position.y;
	l.projector_rect[2] = p_projector_rect.size.x;
	l.projector_rect[3] = p_projector_rect.size.y;
	lights.push_back(l);

	LightMetadata md;
	md.name = p_name;
	md.type = LIGHT_TYPE_OMNI;
	light_metadata.push_back(md);
}

void LightmapperRD::add_spot_light(const String &p_name, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_range_fade_start, float p_spot_angle, float p_spot_inner_angle, float p_spot_attenuation, float p_size, float p_shadow_blur, const Basis &p_projector_basis, const Rect2 &p_projector_rect) {
	Light l;
	l.type = LIGHT_TYPE_SPOT;
	l.position[0] = p_position.x;
	l.position[1] = p_position.y;
	l.position[2] = p_position.z;
	l.direction[0] = p_direction.x;
	l.direction[1] = p_direction.y;
	l.direction[2] = p_direction.z;
	l.range = p_range;
	l.attenuation = p_attenuation;
	l.cos_spot_angle = Math::cos(Math::deg_to_rad(p_spot_angle));
	l.range_fade_start = p_range_fade_start;
	l.cos_spot_inner_angle = p_spot_inner_angle < 0.0f ? 2.0f : Math::cos(Math::deg_to_rad(CLAMP(p_spot_inner_angle, 0.0f, p_spot_angle)));
	l.inv_spot_attenuation = 1.0f / p_spot_attenuation;
	l.color[0] = p_color.r;
	l.color[1] = p_color.g;
	l.color[2] = p_color.b;
	l.energy = p_energy;
	l.indirect_energy = p_indirect_energy;
	l.static_bake = p_static;
	l.size = p_size;
	l.shadow_blur = p_shadow_blur;
	const Vector3 projector_x = p_projector_basis.get_column(Vector3::AXIS_X).normalized();
	const Vector3 projector_y = p_projector_basis.get_column(Vector3::AXIS_Y).normalized();
	const Vector3 projector_z = p_projector_basis.get_column(Vector3::AXIS_Z).normalized();
	l.projector_x[0] = projector_x.x;
	l.projector_x[1] = projector_x.y;
	l.projector_x[2] = projector_x.z;
	l.projector_y[0] = projector_y.x;
	l.projector_y[1] = projector_y.y;
	l.projector_y[2] = projector_y.z;
	l.projector_z[0] = projector_z.x;
	l.projector_z[1] = projector_z.y;
	l.projector_z[2] = projector_z.z;
	l.projector_rect[0] = p_projector_rect.position.x;
	l.projector_rect[1] = p_projector_rect.position.y;
	l.projector_rect[2] = p_projector_rect.size.x;
	l.projector_rect[3] = p_projector_rect.size.y;
	lights.push_back(l);

	LightMetadata md;
	md.name = p_name;
	md.type = LIGHT_TYPE_SPOT;
	light_metadata.push_back(md);
}

void LightmapperRD::add_area_light(const String &p_name, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_range_fade_start, const Vector3 &p_area_width, const Vector3 &p_area_height, float p_size, float p_shadow_blur, const Rect2 &p_texture_rect, float p_max_mipmap) {
	Light l;
	l.type = LIGHT_TYPE_AREA;
	l.position[0] = p_position.x;
	l.position[1] = p_position.y;
	l.position[2] = p_position.z;
	l.direction[0] = p_direction.x;
	l.direction[1] = p_direction.y;
	l.direction[2] = p_direction.z;
	l.area_width[0] = p_area_width.x;
	l.area_width[1] = p_area_width.y;
	l.area_width[2] = p_area_width.z;
	l.area_height[0] = p_area_height.x;
	l.area_height[1] = p_area_height.y;
	l.area_height[2] = p_area_height.z;
	l.range = p_range;
	l.attenuation = p_attenuation;
	l.range_fade_start = p_range_fade_start;
	l.color[0] = p_color.r;
	l.color[1] = p_color.g;
	l.color[2] = p_color.b;
	l.energy = p_energy;
	l.indirect_energy = p_indirect_energy;
	l.static_bake = p_static;
	l.size = p_size;
	l.shadow_blur = p_shadow_blur;

	if (RenderingServer::get_singleton()->get_current_rendering_method() == "gl_compatibility") {
		// area light textures unsupported in compat
		l.area_texture_rect[0] = 0.0;
		l.area_texture_rect[1] = 0.0;
		l.area_texture_rect[2] = 0.0;
		l.area_texture_rect[3] = 0.0;
	} else {
		l.area_texture_rect[0] = p_texture_rect.position.x;
		l.area_texture_rect[1] = p_texture_rect.position.y;
		l.area_texture_rect[2] = p_texture_rect.size.x;
		l.area_texture_rect[3] = p_texture_rect.size.y;
	}
	l.cos_spot_angle = p_max_mipmap;
	lights.push_back(l);

	LightMetadata md;
	md.name = p_name;
	md.type = LIGHT_TYPE_AREA;
	light_metadata.push_back(md);
}

void LightmapperRD::add_area_light_atlas(const Vector2i &p_size, int p_mipmap_count, const PackedByteArray &p_atlas_data) {
	area_light_atlas.mipmap_count = p_mipmap_count;
	area_light_atlas.size = p_size;
	area_light_atlas.atlas_data = p_atlas_data;
}

void LightmapperRD::add_probe(const Vector3 &p_position) {
	Probe probe;
	probe.position[0] = p_position.x;
	probe.position[1] = p_position.y;
	probe.position[2] = p_position.z;
	probe.position[3] = 0;
	probe_positions.push_back(probe);
}

void LightmapperRD::_plot_triangle_into_triangle_index_list(int p_size, const Vector3i &p_ofs, const AABB &p_bounds, const Vector3 p_points[3], uint32_t p_triangle_index, LocalVector<TriangleSort> &p_triangles_sort, uint32_t p_grid_size) {
	int half_size = p_size / 2;

	for (int i = 0; i < 8; i++) {
		AABB aabb = p_bounds;
		aabb.size *= 0.5;
		Vector3i n = p_ofs;

		if (i & 1) {
			aabb.position.x += aabb.size.x;
			n.x += half_size;
		}
		if (i & 2) {
			aabb.position.y += aabb.size.y;
			n.y += half_size;
		}
		if (i & 4) {
			aabb.position.z += aabb.size.z;
			n.z += half_size;
		}

		{
			Vector3 qsize = aabb.size * 0.5; //quarter size, for fast aabb test

			if (!Geometry3D::triangle_box_overlap(aabb.position + qsize, qsize, p_points)) {
				//does not fit in child, go on
				continue;
			}
		}

		if (half_size == 1) {
			//got to the end
			TriangleSort ts;
			ts.cell_index = n.x + (n.y * p_grid_size) + (n.z * p_grid_size * p_grid_size);
			ts.triangle_index = p_triangle_index;
			ts.triangle_aabb.position = p_points[0];
			ts.triangle_aabb.size = Vector3();
			ts.triangle_aabb.expand_to(p_points[1]);
			ts.triangle_aabb.expand_to(p_points[2]);
			p_triangles_sort.push_back(ts);
		} else {
			_plot_triangle_into_triangle_index_list(half_size, n, aabb, p_points, p_triangle_index, p_triangles_sort, p_grid_size);
		}
	}
}

void LightmapperRD::_sort_triangle_clusters(uint32_t p_cluster_size, uint32_t p_cluster_index, uint32_t p_index_start, uint32_t p_count, LocalVector<TriangleSort> &p_triangle_sort, LocalVector<ClusterAABB> &p_cluster_aabb) {
	if (p_count == 0) {
		return;
	}

	// Compute AABB for all triangles in the range.
	SortArray<TriangleSort, TriangleSortAxis<0>> triangle_sorter_x;
	SortArray<TriangleSort, TriangleSortAxis<1>> triangle_sorter_y;
	SortArray<TriangleSort, TriangleSortAxis<2>> triangle_sorter_z;
	AABB cluster_aabb = p_triangle_sort[p_index_start].triangle_aabb;
	for (uint32_t i = 1; i < p_count; i++) {
		cluster_aabb.merge_with(p_triangle_sort[p_index_start + i].triangle_aabb);
	}

	if (p_count > p_cluster_size) {
		int longest_axis_index = cluster_aabb.get_longest_axis_index();
		switch (longest_axis_index) {
			case 0:
				triangle_sorter_x.sort(&p_triangle_sort[p_index_start], p_count);
				break;
			case 1:
				triangle_sorter_y.sort(&p_triangle_sort[p_index_start], p_count);
				break;
			case 2:
				triangle_sorter_z.sort(&p_triangle_sort[p_index_start], p_count);
				break;
			default:
				DEV_ASSERT(false && "Invalid axis returned by AABB.");
				break;
		}

		uint32_t left_cluster_count = Math::next_power_of_2(p_count / 2);
		left_cluster_count = MAX(left_cluster_count, p_cluster_size);
		left_cluster_count = MIN(left_cluster_count, p_count);
		_sort_triangle_clusters(p_cluster_size, p_cluster_index, p_index_start, left_cluster_count, p_triangle_sort, p_cluster_aabb);

		if (left_cluster_count < p_count) {
			uint32_t cluster_index_right = p_cluster_index + (left_cluster_count / p_cluster_size);
			_sort_triangle_clusters(p_cluster_size, cluster_index_right, p_index_start + left_cluster_count, p_count - left_cluster_count, p_triangle_sort, p_cluster_aabb);
		}
	} else {
		ClusterAABB &aabb = p_cluster_aabb[p_cluster_index];
		Vector3 aabb_end = cluster_aabb.get_end();
		aabb.min_bounds[0] = cluster_aabb.position.x;
		aabb.min_bounds[1] = cluster_aabb.position.y;
		aabb.min_bounds[2] = cluster_aabb.position.z;
		aabb.max_bounds[0] = aabb_end.x;
		aabb.max_bounds[1] = aabb_end.y;
		aabb.max_bounds[2] = aabb_end.z;
	}
}

Lightmapper::BakeError LightmapperRD::_blit_meshes_into_atlas(RenderingDevice *p_rd, RID &r_albedo_texture, RID &r_emission_texture, int p_max_texture_size, int p_device_max_texture_size, int p_denoiser_range, bool p_expand_for_oidn, AABB &bounds, Size2i &atlas_size, int &atlas_slices, float p_supersampling_factor, BakeStepFunc p_step_function, void *p_bake_userdata) {
	Vector<Size2i> sizes;
	// OIDN runs on the supersampled atlas, so its context only needs the seam margin width (denoiser range + 3 atlas texels),
	// plus 2 output texels so filtering after downsampling stays inside the padding.
	const int oidn_padding = MAX(p_denoiser_range + 3, int(Math::ceil(2.0f * p_supersampling_factor)));
	// Total padding around each mesh, split evenly on both sides. It is scaled when the
	// lightmap is downsampled at the end of the bake, otherwise it would be insufficient.
	const Size2i padding = p_expand_for_oidn ? Size2i(oidn_padding * 2, oidn_padding * 2) : Size2i(2, 2).maxi(p_denoiser_range) * p_supersampling_factor;
	const Vector3i padding_offset(padding.x / 2, padding.y / 2, 0);

	Size2i min_size;
	for (int m_i = 0; m_i < mesh_instances.size(); m_i++) {
		sizes.push_back(mesh_instances[m_i].data.lightmap_size + padding);
		min_size = min_size.max(sizes[m_i]);
	}

	const int atlas_size_limit = MIN(int(p_max_texture_size * p_supersampling_factor), p_device_max_texture_size);
	if (min_size.width > atlas_size_limit || min_size.height > atlas_size_limit) {
		return MAX(min_size.width, min_size.height) > p_device_max_texture_size ? BAKE_ERROR_TEXTURE_EXCEEDS_DEVICE_LIMIT : BAKE_ERROR_TEXTURE_EXCEEDS_MAX_SIZE;
	}

	if (p_step_function) {
		if (p_step_function(0.1, RTR("Determining optimal atlas size"), p_bake_userdata, true)) {
			return BAKE_ERROR_USER_ABORTED;
		}
	}

	Size2i best_atlas_size;
	int best_atlas_slices = 0;
	int64_t best_atlas_memory = INT64_MAX;
	Vector<Vector3i> best_atlas_offsets;

	// Determine the texture array size using the least memory by bruteforce fitting,
	// trying both skyline heuristics since neither is always tighter.
	// Heights are not limited to powers of two, so the last layer is not mostly empty.
	const int height_step = 64;
	for (int width = Math::nearest_power_of_2_templated(min_size.width); width <= atlas_size_limit; width *= 2) {
		for (int best_fit = 0; best_fit < 2; best_fit++) {
			for (int height = Math::division_round_up(min_size.height, height_step) * height_step; height <= MIN(width, atlas_size_limit); height += height_step) {
				const Size2i candidate_size(width, height);
				Vector<Vector2i> source_sizes = sizes;
				Vector<int> source_indices;
				source_indices.resize(sizes.size());
				for (int i = 0; i < source_indices.size(); i++) {
					source_indices.write[i] = i;
				}
				Vector<Vector3i> atlas_offsets;
				atlas_offsets.resize(source_sizes.size());

				int slices = 0;
				while (source_sizes.size() > 0) {
					Vector<Vector3i> offsets = Geometry2D::partial_pack_rects(source_sizes, candidate_size, best_fit);
					Vector<int> new_indices;
					Vector<Vector2i> new_sources;
					for (int i = 0; i < offsets.size(); i++) {
						Vector3i ofs = offsets[i];
						int sidx = source_indices[i];
						if (ofs.z > 0) {
							//valid
							ofs.z = slices;
							atlas_offsets.write[sidx] = ofs + padding_offset;
						} else {
							new_indices.push_back(sidx);
							new_sources.push_back(source_sizes[i]);
						}
					}

					source_sizes = new_sources;
					source_indices = new_indices;
					slices++;
				}

				const int64_t mem_used = int64_t(width) * height * slices;
				// On ties, prefer fewer layers.
				if (mem_used < best_atlas_memory || (mem_used == best_atlas_memory && slices < best_atlas_slices)) {
					best_atlas_size = candidate_size;
					best_atlas_offsets = atlas_offsets;
					best_atlas_slices = slices;
					best_atlas_memory = mem_used;
				}
				if (slices == 1) {
					break; // Taller single layers at this width only use more memory.
				}
			}
		}
	}
	if (best_atlas_slices == 0) {
		return BAKE_ERROR_ATLAS_TOO_SMALL;
	}
	atlas_size = best_atlas_size;
	atlas_slices = best_atlas_slices;

	if (p_step_function) {
		if (p_step_function(0.2, RTR("Blitting albedo and emission"), p_bake_userdata, true)) {
			return BAKE_ERROR_USER_ABORTED;
		}
	}

	// Assign UV positions before consuming the source images.
	for (int m_i = 0; m_i < mesh_instances.size(); m_i++) {
		MeshInstance &mi = mesh_instances.write[m_i];
		mi.offset.x = best_atlas_offsets[m_i].x;
		mi.offset.y = best_atlas_offsets[m_i].y;
		mi.slice = best_atlas_offsets[m_i].z;
	}

	RD::TextureFormat texture_format;
	texture_format.width = atlas_size.width;
	texture_format.height = atlas_size.height;
	texture_format.array_layers = atlas_slices;
	texture_format.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	texture_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	texture_format.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
	r_albedo_texture = p_rd->texture_create(texture_format, RD::TextureView());
	ERR_FAIL_COND_V(r_albedo_texture.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	texture_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
	texture_format.format = RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32;
	r_emission_texture = p_rd->texture_create(texture_format, RD::TextureView());
	ERR_FAIL_COND_V(r_emission_texture.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	// Build one layer at a time. This avoids overlapping every source image with
	// every fully allocated atlas layer at the peak of CPU memory usage.
	int processed_meshes = 0;
	for (int slice = 0; slice < atlas_slices; slice++) {
		Ref<Image> albedo = Image::create_empty(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBA8);
		albedo->set_as_black();

		Ref<Image> emission = Image::create_empty(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH);
		emission->set_as_black();

		for (int m_i = 0; m_i < mesh_instances.size(); m_i++) {
			MeshInstance &mi = mesh_instances.write[m_i];
			if (mi.slice != slice) {
				continue;
			}
			if (mi.data.albedo_on_uv2.is_null() || mi.data.emission_on_uv2.is_null()) {
				ERR_FAIL_NULL_V(bake_material_func, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
				if (p_step_function && p_step_function(0.1 + float(processed_meshes) / MAX(1, mesh_instances.size()) * 0.1, vformat(RTR("Preparing material %d/%d"), processed_meshes + 1, mesh_instances.size()), p_bake_userdata, false)) {
					return BAKE_ERROR_USER_ABORTED;
				}
				ERR_FAIL_COND_V(mi.data.material_index < 0, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
				BakeError err = bake_material_func(mi.data.material_index, mi.data.lightmap_size, mi.data.albedo_on_uv2, mi.data.emission_on_uv2, bake_material_userdata);
				if (err != BAKE_OK) {
					return err;
				}
			}
			ERR_FAIL_COND_V(mi.data.albedo_on_uv2.is_null() || mi.data.albedo_on_uv2->is_empty(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			ERR_FAIL_COND_V(mi.data.emission_on_uv2.is_null() || mi.data.emission_on_uv2->is_empty(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			ERR_FAIL_COND_V(mi.data.albedo_on_uv2->get_size() != mi.data.lightmap_size, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			ERR_FAIL_COND_V(mi.data.emission_on_uv2->get_size() != mi.data.lightmap_size, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			albedo->blit_rect(mi.data.albedo_on_uv2, Rect2i(Vector2i(), mi.data.lightmap_size), mi.offset);
			emission->blit_rect(mi.data.emission_on_uv2, Rect2i(Vector2i(), mi.data.lightmap_size), mi.offset);
			{
				// Estimate each triangle's emitted power (luminance * area) for emissive importance sampling.
				// A few emission taps are enough: the pdf only steers samples, the shader reads the real emission.
				const Ref<Image> &emission_image = mi.data.emission_on_uv2;
				const Vector2 image_size = Vector2(mi.data.lightmap_size);
				LocalVector<float> power;
				power.resize(mi.data.points.size() / 3);
				bool emits = false;
				for (uint32_t t = 0; t < power.size(); t++) {
					const Vector2 *uv = &mi.data.uv2[t * 3];
					const Vector3 *p = &mi.data.points[t * 3];
					const Vector2 center = (uv[0] + uv[1] + uv[2]) / 3.0;
					Color sum;
					for (int s = 0; s < 4; s++) {
						const Vector2 tap = (s == 3 ? center : center.lerp(uv[s], 0.5)) * image_size;
						sum += emission_image->get_pixelv(Vector2i(tap.clamp(Vector2(), image_size - Vector2(1, 1))));
					}
					power[t] = MAX((sum * 0.25).get_luminance(), 0.0f) * (p[1] - p[0]).cross(p[2] - p[0]).length() * 0.5f;
					emits = emits || power[t] > 0.0f;
				}
				if (emits) {
					mi.emissive_power = power;
				}
			}
			mi.data.albedo_on_uv2.unref();
			mi.data.emission_on_uv2.unref();
			processed_meshes++;
		}

#ifdef DEBUG_TEXTURES
		albedo->save_png("res://0_albedo_" + itos(slice) + ".png");
		emission->save_png("res://0_emission_" + itos(slice) + ".png");
#endif
		ERR_FAIL_COND_V(p_rd->texture_update(r_albedo_texture, slice, albedo->get_data()) != OK, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
		ERR_FAIL_COND_V(p_rd->texture_update(r_emission_texture, slice, _pack_r11g11b10f(emission)) != OK, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	}

	return BAKE_OK;
}

Error LightmapperRD::_create_software_acceleration_structure(RenderingDevice *rd, Span<Vertex> vertex_array, Span<Triangle> triangles, const AABB &bounds, int grid_size, uint32_t p_cluster_size, RID &r_triangle_indices_buffer, RID &r_cluster_indices_buffer, RID &r_cluster_aabbs_buffer, RID &grid_texture) {
	LocalVector<uint32_t> cluster_indices;
	LocalVector<ClusterAABB> cluster_aabbs;
	Vector<uint32_t> triangle_indices;
	Vector<uint32_t> grid_indices;
	//fill list of triangles in grid
	LocalVector<TriangleSort> triangle_sort;
	for (uint32_t i = 0; i < triangles.size(); i++) {
		const Triangle &t = triangles[i];
		Vector3 face[3] = {
			Vector3(vertex_array[t.indices[0]].position[0], vertex_array[t.indices[0]].position[1], vertex_array[t.indices[0]].position[2]),
			Vector3(vertex_array[t.indices[1]].position[0], vertex_array[t.indices[1]].position[1], vertex_array[t.indices[1]].position[2]),
			Vector3(vertex_array[t.indices[2]].position[0], vertex_array[t.indices[2]].position[1], vertex_array[t.indices[2]].position[2])
		};
		_plot_triangle_into_triangle_index_list(grid_size, Vector3i(), bounds, face, i, triangle_sort, grid_size);
	}
	//sort it
	triangle_sort.sort();

	triangle_indices.resize(triangle_sort.size());
	grid_indices.resize(grid_size * grid_size * grid_size * 2);
	memset(grid_indices.ptrw(), 0, grid_indices.size() * sizeof(uint32_t));

	{
		// Fill grid with cell indices.
		uint32_t last_cell = 0xFFFFFFFF;
		uint32_t *giw = grid_indices.ptrw();
		uint32_t cluster_count = 0;
		uint32_t solid_cell_count = 0;
		for (uint32_t i = 0; i < triangle_sort.size(); i++) {
			uint32_t cell = triangle_sort[i].cell_index;
			if (cell != last_cell) {
				giw[cell * 2 + 1] = solid_cell_count;
				solid_cell_count++;
			}

			if ((giw[cell * 2] % p_cluster_size) == 0) {
				// Add an extra cluster every time the triangle counter reaches a multiple of the cluster size.
				cluster_count++;
			}

			giw[cell * 2]++;
			last_cell = cell;
		}

		// Build fixed-size triangle clusters for all the cells to speed up the traversal. A cell can hold multiple clusters that each contain a fixed
		// amount of triangles and an AABB. The tracer will check against the AABBs first to know whether it needs to visit the cell's triangles.
		//
		// The building algorithm will divide the triangles recursively contained inside each cell, sorting by the longest axis of the AABB on each step.
		//
		// - If the amount of triangles is less or equal to the cluster size, the AABB will be stored and the algorithm stops.
		//
		// - The division by two is increased to the next power of two of half the amount of triangles (with cluster size as the minimum value) to
		//   ensure the first half always fills the cluster.

		cluster_indices.resize(solid_cell_count * 2);
		cluster_aabbs.resize(cluster_count);

		uint32_t i = 0;
		uint32_t cluster_index = 0;
		uint32_t solid_cell_index = 0;
		uint32_t *tiw = triangle_indices.ptrw();
		while (i < triangle_sort.size()) {
			cluster_indices[solid_cell_index * 2] = cluster_index;
			cluster_indices[solid_cell_index * 2 + 1] = i;

			uint32_t cell = triangle_sort[i].cell_index;
			uint32_t triangle_count = giw[cell * 2];
			uint32_t cell_cluster_count = (triangle_count + p_cluster_size - 1) / p_cluster_size;
			_sort_triangle_clusters(p_cluster_size, cluster_index, i, triangle_count, triangle_sort, cluster_aabbs);

			for (uint32_t j = 0; j < triangle_count; j++) {
				tiw[i + j] = triangle_sort[i + j].triangle_index;
			}

			i += triangle_count;
			cluster_index += cell_cluster_count;
			solid_cell_index++;
		}
	}

	// Software descriptors must also remain valid for empty/degenerate grids.
	if (triangle_indices.is_empty()) {
		triangle_indices.push_back(0);
	}
	if (cluster_indices.is_empty()) {
		cluster_indices.push_back(0);
	}
	if (cluster_aabbs.is_empty()) {
		cluster_aabbs.push_back(ClusterAABB{});
	}
	if (grid_indices.is_empty()) {
		grid_indices.resize(2);
		grid_indices.fill(0);
	}
	for (RID *resource : { &r_triangle_indices_buffer, &r_cluster_indices_buffer, &r_cluster_aabbs_buffer, &grid_texture }) {
		if (resource->is_valid()) {
			rd->free_rid(*resource);
			*resource = RID();
		}
	}
	r_triangle_indices_buffer = rd->storage_buffer_create(triangle_indices.size() * sizeof(uint32_t), triangle_indices.span().reinterpret<uint8_t>());

	r_cluster_indices_buffer = rd->storage_buffer_create(cluster_indices.size() * sizeof(uint32_t), cluster_indices.span().reinterpret<uint8_t>());

	r_cluster_aabbs_buffer = rd->storage_buffer_create(cluster_aabbs.size() * sizeof(ClusterAABB), cluster_aabbs.span().reinterpret<uint8_t>());

	{ //grid

		RD::TextureFormat tf;
		tf.width = grid_size;
		tf.height = grid_size;
		tf.depth = grid_size;
		tf.texture_type = RD::TEXTURE_TYPE_3D;
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;

		Vector<Vector<uint8_t>> texdata;
		texdata.resize(1);
		//grid and indices
		tf.format = RD::DATA_FORMAT_R32G32_UINT;
		texdata.write[0] = grid_indices.to_byte_array();
		grid_texture = rd->texture_create(tf, RD::TextureView(), texdata);
	}
	return r_triangle_indices_buffer.is_valid() && r_cluster_indices_buffer.is_valid() && r_cluster_aabbs_buffer.is_valid() && grid_texture.is_valid() ? OK : ERR_CANT_CREATE;
}

Error LightmapperRD::_create_acceleration_structures(RenderingDevice *rd, Size2i atlas_size, int atlas_slices, AABB &bounds, int grid_size, uint32_t p_cluster_size, Vector<Probe> &p_probe_positions, Vector<int> &slice_triangle_count, Vector<int> &slice_seam_count, Vector<Vector<int>> &r_slice_seam_sources, RID &vertex_buffer, RID &triangle_buffer, RID &lights_buffer, RID &r_triangle_indices_buffer, RID &r_cluster_indices_buffer, RID &r_cluster_aabbs_buffer, RID &probe_positions_buffer, RID &grid_texture, RID &seams_buffer, RaytracingResources &r_raytracing, BakeStepFunc p_step_function, void *p_bake_userdata) {
	HashMap<Vertex, uint32_t, VertexHash> vertex_map;

	//fill triangles array and vertex array
	LocalVector<Triangle> triangles;
	LocalVector<Vertex> vertex_array;
	LocalVector<Seam> seams;
	LocalVector<LightmapSeamEdge> mesh_edges;

	slice_triangle_count.resize(atlas_slices);
	slice_seam_count.resize(atlas_slices);
	r_slice_seam_sources.resize(atlas_slices);

	for (int i = 0; i < atlas_slices; i++) {
		slice_triangle_count.write[i] = 0;
		slice_seam_count.write[i] = 0;
		r_slice_seam_sources.write[i].clear();
	}

	bounds = AABB();

	// Each record draws one side, so the other side may be on a different atlas slice.
	seams_to_stitch.clear();
	auto add_seam = [&](LightmapSeamEdge p_a, LightmapSeamEdge p_b) {
		bool continuous = false;
		for (int side = 0; side < 2; side++) {
			Seam seam;
			for (int endpoint = 0; endpoint < 2; endpoint++) {
				seam.dst_uv[endpoint * 2] = p_a.uv[endpoint].x;
				seam.dst_uv[endpoint * 2 + 1] = p_a.uv[endpoint].y;
				seam.src_uv[endpoint * 2] = p_b.uv[endpoint].x;
				seam.src_uv[endpoint * 2 + 1] = p_b.uv[endpoint].y;
				for (int axis = 0; axis < 3; axis++) {
					seam.normal[endpoint][axis] = p_a.normal[endpoint][axis];
				}
			}
			seam.slice = p_a.slice;
			seam.src_slice = p_b.slice;
			seam.mesh = p_a.mesh + 1; // Zero identifies unused atlas texels.
			seam.src_mesh = p_b.mesh + 1;
			seam.opposite_uv[0] = p_b.opposite_uv.x;
			seam.opposite_uv[1] = p_b.opposite_uv.y;
			seam.opposite_uv[2] = p_a.opposite_uv.x;
			seam.opposite_uv[3] = p_a.opposite_uv.y;
			for (int axis = 0; axis < 3; axis++) {
				seam.source_normal[0][axis] = p_b.normal[0][axis];
				seam.source_normal[1][axis] = p_b.normal[1][axis];
				seam.source_normal[2][axis] = p_b.opposite_normal[axis];
			}
			Transform2D uv_transform;
			LightmapSeamEdge adjacent = p_b;
			adjacent.mesh = p_a.mesh + 1;
			Vector2 overlap;
			Vector2 other_overlap;
			const bool internal_seam = p_a.mesh == p_b.mesh;
			const bool valid_transform = internal_seam ? p_a.get_uv_transform(p_b, uv_transform, true) : p_a.get_overlap(adjacent, overlap, other_overlap) && p_a.get_uv_transform(p_b, uv_transform);
			if (valid_transform) {
				for (int row = 0; row < 2; row++) {
					for (int column = 0; column < 3; column++) {
						seam.uv_transform[row][column] = uv_transform[column][row];
					}
				}
				seam.uv_transform[0][3] = 1.0f;
				continuous = true;
				Vector<int> &sources = r_slice_seam_sources.write[p_a.slice];
				if (!sources.has(p_b.slice)) {
					sources.push_back(p_b.slice);
				}
			}
			seams.push_back(seam);
			slice_seam_count.write[p_a.slice]++;
			SWAP(p_a, p_b);
		}
		if (continuous) {
			// Only seams validated as continuous (coplanar or smooth across the edge), and one record
			// for both sides: the stitching constraint is symmetric.
			seams_to_stitch.push_back(seams[seams.size() - 2]);
		}
	};

	auto make_edge = [](const Edge &p_edge, const EdgeUV2 &p_uv, uint32_t p_mesh, uint32_t p_slice) {
		LightmapSeamEdge edge;
		edge.position[0] = p_edge.a;
		edge.position[1] = p_edge.b;
		edge.normal[0] = p_edge.na;
		edge.normal[1] = p_edge.nb;
		edge.uv[0] = p_uv.a;
		edge.uv[1] = p_uv.b;
		edge.opposite_vertex = p_uv.opposite_vertex;
		edge.opposite_normal = p_uv.opposite_normal;
		edge.opposite_uv = p_uv.opposite_uv;
		edge.mesh = p_mesh;
		edge.slice = p_slice;
		return edge;
	};

	for (int m_i = 0; m_i < mesh_instances.size(); m_i++) {
		if (p_step_function) {
			float p = float(m_i + 1) / MAX(1, mesh_instances.size()) * 0.1;
			p_step_function(0.3 + p, vformat(RTR("Plotting mesh into acceleration structure %d/%d"), m_i + 1, mesh_instances.size()), p_bake_userdata, false);
		}

		HashMap<Edge, EdgeUV2, EdgeHash> edges;

		MeshInstance &mi = mesh_instances.write[m_i];

		Vector2 uv_scale = Vector2(mi.data.lightmap_size) / Vector2(atlas_size);
		Vector2 uv_offset = Vector2(mi.offset) / Vector2(atlas_size);
		if (m_i == 0) {
			bounds.position = mi.data.points[0];
		}

		for (int i = 0; i < mi.data.points.size(); i += 3) {
			Vector3 vtxs[3] = { mi.data.points[i + 0], mi.data.points[i + 1], mi.data.points[i + 2] };
			Vector2 uvs[3] = { mi.data.uv2[i + 0] * uv_scale + uv_offset, mi.data.uv2[i + 1] * uv_scale + uv_offset, mi.data.uv2[i + 2] * uv_scale + uv_offset };
			Vector3 normal[3] = { mi.data.normal[i + 0], mi.data.normal[i + 1], mi.data.normal[i + 2] };

			AABB taabb;
			Triangle t;
			t.slice = mi.slice;
			t.source_triangle = i / 3;
			for (int k = 0; k < 3; k++) {
				bounds.expand_to(vtxs[k]);

				Vertex v;
				v.position[0] = vtxs[k].x;
				v.position[1] = vtxs[k].y;
				v.position[2] = vtxs[k].z;
				v.uv[0] = uvs[k].x;
				v.uv[1] = uvs[k].y;
				v.normal_xy[0] = normal[k].x;
				v.normal_xy[1] = normal[k].y;
				v.normal_z = normal[k].z;

				uint32_t *indexptr = vertex_map.getptr(v);

				if (indexptr) {
					t.indices[k] = *indexptr;
				} else {
					uint32_t new_index = vertex_map.size();
					t.indices[k] = new_index;
					vertex_map[v] = new_index;
					vertex_array.push_back(v);
				}

				if (k == 0) {
					taabb.position = vtxs[k];
				} else {
					taabb.expand_to(vtxs[k]);
				}
			}

			//compute seams that will need to be blended later
			for (int k = 0; k < 3; k++) {
				int n = (k + 1) % 3;

				Edge edge(vtxs[k], vtxs[n], normal[k], normal[n]);
				EdgeUV2 uv2(uvs[k], uvs[n]);
				uv2.opposite_vertex = vtxs[(k + 2) % 3];
				uv2.opposite_normal = normal[(k + 2) % 3];
				uv2.opposite_uv = uvs[(k + 2) % 3];

				if (edge.b == edge.a) {
					continue; //degenerate, somehow
				}
				if (edge.b < edge.a) {
					SWAP(edge.a, edge.b);
					SWAP(edge.na, edge.nb);
					SWAP(uv2.a, uv2.b);
				}

				EdgeUV2 *euv2 = edges.getptr(edge);
				if (!euv2) {
					edges[edge] = uv2;
				} else {
					euv2->users++;
					if (*euv2 == uv2) {
						continue; // seam shared UV space, no need to blend
					}
					if (euv2->seam_found) {
						continue; //bad geometry
					}
					euv2->seam_found = true;

					// Smooth-shaded hard corners (e.g. a box with averaged normals) share
					// normals across the edge, but their faces see very different light.
					// Blending them darkens the edges, so only blend bends up to 60 degrees.
					const Vector3 edge_dir = (edge.b - edge.a).normalized();
					Vector3 inward = uv2.opposite_vertex - edge.a;
					Vector3 other_inward = euv2->opposite_vertex - edge.a;
					inward = (inward - edge_dir * inward.dot(edge_dir)).normalized();
					other_inward = (other_inward - edge_dir * other_inward.dot(edge_dir)).normalized();
					if (inward.dot(other_inward) > -0.5) {
						continue;
					}

					add_seam(make_edge(edge, uv2, m_i, mi.slice), make_edge(edge, *euv2, m_i, mi.slice));
				}
			}

			t.min_bounds[0] = taabb.position.x;
			t.min_bounds[1] = taabb.position.y;
			t.min_bounds[2] = taabb.position.z;
			t.max_bounds[0] = taabb.position.x + MAX(taabb.size.x, 0.0001);
			t.max_bounds[1] = taabb.position.y + MAX(taabb.size.y, 0.0001);
			t.max_bounds[2] = taabb.position.z + MAX(taabb.size.z, 0.0001);

			t.cull_mode = RSE::CULL_MODE_BACK;
			t.alpha_scissor_threshold = mi.data.alpha_scissor_threshold.is_empty() ? -1.0f : mi.data.alpha_scissor_threshold[i / 3];

			RID material = mi.data.material[i];
			if (material.is_valid()) {
				t.cull_mode = RSG::material_storage->material_get_cull_mode(material);
			}
			t.mesh = m_i + 1;
			// Holds the power until the triangles are sorted, then becomes the area pdf.
			t.emissive_area_pdf = mi.emissive_power.is_empty() ? 0.0f : mi.emissive_power[i / 3];
			triangles.push_back(t);
			slice_triangle_count.write[t.slice]++;
		}

		// Internal edges (including UV seams) have already been handled above.
		// Keep unmatched edges with their normals, so hard edges of closed modules
		// can still connect to a coplanar face belonging to another mesh.
		for (const KeyValue<Edge, EdgeUV2> &E : edges) {
			if (E.value.users != 1) {
				continue;
			}
			mesh_edges.push_back(make_edge(E.key, E.value, m_i, mi.slice));
		}
	}

	{
		// Query only nearby edges instead of comparing every pair in the scene.
		// The vector is complete before inserting pointers into the BVH.
		DynamicBVH edge_bvh;
		for (LightmapSeamEdge &edge : mesh_edges) {
			auto stitch_edge = [&](void *p_data) {
				const LightmapSeamEdge &other = *static_cast<LightmapSeamEdge *>(p_data);
				Vector2 interval;
				Vector2 other_interval;
				if (edge.get_overlap(other, interval, other_interval)) {
					LightmapSeamEdge a = edge;
					LightmapSeamEdge b = other;
					for (int endpoint = 0; endpoint < 2; endpoint++) {
						a.position[endpoint] = edge.position[0].lerp(edge.position[1], interval[endpoint]);
						a.uv[endpoint] = edge.uv[0].lerp(edge.uv[1], interval[endpoint]);
						a.normal[endpoint] = edge.normal[0].lerp(edge.normal[1], interval[endpoint]).normalized();
						b.position[endpoint] = other.position[0].lerp(other.position[1], other_interval[endpoint]);
						b.uv[endpoint] = other.uv[0].lerp(other.uv[1], other_interval[endpoint]);
						b.normal[endpoint] = other.normal[0].lerp(other.normal[1], other_interval[endpoint]).normalized();
					}
					add_seam(a, b);
				}
				return false; // Continue querying all overlapping segments (including T-junctions).
			};
			edge_bvh.aabb_query(edge.get_aabb(), stitch_edge);
			edge_bvh.insert(edge.get_aabb(), &edge);
			edge_bvh.optimize_incremental(1);
		}
	}

	//also consider probe positions for bounds
	for (int i = 0; i < p_probe_positions.size(); i++) {
		Vector3 pp(p_probe_positions[i].position[0], p_probe_positions[i].position[1], p_probe_positions[i].position[2]);
		bounds.expand_to(pp);
	}
	bounds.grow_by(0.1); //grow a bit to avoid numerical error

	triangles.sort(); //sort by slice
	_create_raytracing_acceleration_structure(rd, triangles.span(), r_raytracing);
	seams.sort();

	{
		// Emissive importance sampling: pick triangles proportionally to their power, see sample_emissive_light().
		emissive_table.clear();
		double total_power = 0.0;
		for (const Triangle &t : triangles) {
			total_power += t.emissive_area_pdf;
		}
		emissive_total_power = total_power;
		double cdf = 0.0;
		for (uint32_t i = 0; i < triangles.size(); i++) {
			if (triangles[i].emissive_area_pdf <= 0.0f) {
				continue;
			}
			cdf += triangles[i].emissive_area_pdf / total_power;
			float cdf_value = float(cdf);
			uint32_t cdf_bits;
			memcpy(&cdf_bits, &cdf_value, sizeof(cdf_bits));
			emissive_table.push_back(i);
			emissive_table.push_back(cdf_bits);
		}
		if (!emissive_table.is_empty()) {
			const float one = 1.0f; // Guard against rounding so the search always finds a triangle.
			memcpy(&emissive_table[emissive_table.size() - 1], &one, sizeof(one));
		}
		// The pdf comes from the float CDF the shader searches, not the exact probability:
		// with many emitters an interval can round to zero, and that triangle is never picked.
		float previous_cdf = 0.0f;
		for (uint32_t e = 0; e < emissive_table.size(); e += 2) {
			Triangle &t = triangles[emissive_table[e]];
			Vector3 p[3];
			for (int k = 0; k < 3; k++) {
				const Vertex &v = vertex_array[t.indices[k]];
				p[k] = Vector3(v.position[0], v.position[1], v.position[2]);
			}
			const float area = (p[1] - p[0]).cross(p[2] - p[0]).length() * 0.5;
			float cdf_value;
			memcpy(&cdf_value, &emissive_table[e + 1], sizeof(cdf_value));
			t.emissive_area_pdf = area > 0.0f ? (cdf_value - previous_cdf) / area : 0.0f;
			previous_cdf = cdf_value;
		}
	}
	for (Vector<int> &sources : r_slice_seam_sources) {
		// Preserve source order when equally close margins overlap.
		sources.sort();
	}

	if (p_step_function) {
		p_step_function(0.4, RTR("Optimizing acceleration structure"), p_bake_userdata, true);
	}

	/*****************************/
	/*** CREATE GPU STRUCTURES ***/
	/*****************************/

	lights.sort();
	light_metadata.sort();

	static_assert(sizeof(Seam) == 176); // Includes three source-normal vec4s; matches GLSL std430.
	static_assert(sizeof(RasterSeamsPushConstant) == 28);

	{ //buffers
		vertex_buffer = rd->storage_buffer_create(vertex_array.size() * sizeof(Vertex), vertex_array.span().reinterpret<uint8_t>());

		triangle_buffer = rd->storage_buffer_create(triangles.size() * sizeof(Triangle), triangles.span().reinterpret<uint8_t>());

		// Even when there are no lights, the buffer must exist.
		static const Light empty_lights[1];
		Span<uint8_t> lb = (lights.is_empty() ? Span(empty_lights) : lights.span()).reinterpret<uint8_t>();
		lights_buffer = rd->storage_buffer_create(lb.size(), lb);

		// Even when there are no seams, the buffer must exist.
		static const Seam empty_seams[1];
		Span<uint8_t> sb = (seams.is_empty() ? Span(empty_seams) : seams.span()).reinterpret<uint8_t>();
		seams_buffer = rd->storage_buffer_create(sb.size(), sb);

		// Even when there are no probes, the buffer must exist.
		static const Probe empty_probes[1];
		Span<uint8_t> pb = (p_probe_positions.is_empty() ? Span(empty_probes) : p_probe_positions.span()).reinterpret<uint8_t>();
		probe_positions_buffer = rd->storage_buffer_create(pb.size(), pb);
	}

	if (vertex_buffer.is_null() || triangle_buffer.is_null() || lights_buffer.is_null() || seams_buffer.is_null() || probe_positions_buffer.is_null()) {
		return ERR_CANT_CREATE;
	}
	if (r_raytracing.tlas.is_valid()) {
		return OK;
	}
	return _create_software_acceleration_structure(rd, vertex_array.span(), triangles.span(), bounds, grid_size, p_cluster_size, r_triangle_indices_buffer, r_cluster_indices_buffer, r_cluster_aabbs_buffer, grid_texture);
}

void LightmapperRD::_raster_geometry_slice(RenderingDevice *rd, Size2i atlas_size, int p_slice, int grid_size, AABB bounds, float p_bias, const Vector<int> &p_slice_triangle_count, RID position_tex, RID unocclude_tex, RID normal_tex, RID mesh_tex, RID raster_depth_buffer, RID rasterize_shader, RID raster_base_uniform) {
	RID mesh_slice_tex = rd->texture_create_shared_from_slice(RD::TextureView(), mesh_tex, p_slice, 0);
	Vector<RID> fb;
	fb.push_back(position_tex);
	fb.push_back(normal_tex);
	fb.push_back(unocclude_tex);
	fb.push_back(mesh_slice_tex);
	fb.push_back(raster_depth_buffer);
	RID framebuffer = rd->framebuffer_create(fb);

	RD::PipelineDepthStencilState ds;
	ds.enable_depth_test = true;
	ds.enable_depth_write = true;
	ds.depth_compare_operator = RD::COMPARE_OP_LESS; //so it does render same pixel twice

	RID raster_pipeline = rd->render_pipeline_create(rasterize_shader, rd->framebuffer_get_format(framebuffer), RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(), ds, RD::PipelineColorBlendState::create_disabled(4), 0);
	RID raster_pipeline_wire;
	{
		RD::PipelineRasterizationState rw;
		rw.wireframe = true;
		raster_pipeline_wire = rd->render_pipeline_create(rasterize_shader, rd->framebuffer_get_format(framebuffer), RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_TRIANGLES, rw, RD::PipelineMultisampleState(), ds, RD::PipelineColorBlendState::create_disabled(4), 0);
	}

	uint32_t triangle_offset = 0;
	for (int i = 0; i < p_slice; i++) {
		triangle_offset += p_slice_triangle_count[i];
	}
	Vector<Color> clear_colors;
	clear_colors.push_back(Color(0, 0, 0, 0));
	clear_colors.push_back(Color(0, 0, 0, 0));
	clear_colors.push_back(Color(0, 0, 0, 0));
	clear_colors.push_back(Color(0, 0, 0, 0));

	{
		RasterPushConstant raster_push_constant;
		raster_push_constant.atlas_size[0] = atlas_size.x;
		raster_push_constant.atlas_size[1] = atlas_size.y;
		raster_push_constant.base_triangle = triangle_offset;
		raster_push_constant.to_cell_offset[0] = bounds.position.x;
		raster_push_constant.to_cell_offset[1] = bounds.position.y;
		raster_push_constant.to_cell_offset[2] = bounds.position.z;
		raster_push_constant.bias = p_bias;
		raster_push_constant.to_cell_size[0] = (1.0 / bounds.size.x) * float(grid_size);
		raster_push_constant.to_cell_size[1] = (1.0 / bounds.size.y) * float(grid_size);
		raster_push_constant.to_cell_size[2] = (1.0 / bounds.size.z) * float(grid_size);
		raster_push_constant.grid_size[0] = grid_size;
		raster_push_constant.grid_size[1] = grid_size;
		raster_push_constant.grid_size[2] = grid_size;

		raster_push_constant.uv_offset[0] = 0.0f;
		raster_push_constant.uv_offset[1] = 0.0f;

		RD::DrawListID draw_list = rd->draw_list_begin(framebuffer, RD::DRAW_CLEAR_ALL, clear_colors, 1.0f, 0, Rect2(), RDD::BreadcrumbMarker::LIGHTMAPPER_PASS);
		//draw opaque
		rd->draw_list_bind_render_pipeline(draw_list, raster_pipeline);
		rd->draw_list_bind_uniform_set(draw_list, raster_base_uniform, 0);
		rd->draw_list_set_push_constant(draw_list, &raster_push_constant, sizeof(RasterPushConstant));
		rd->draw_list_draw(draw_list, false, 1, p_slice_triangle_count[p_slice] * 3);
		//draw wire
		rd->draw_list_bind_render_pipeline(draw_list, raster_pipeline_wire);
		rd->draw_list_bind_uniform_set(draw_list, raster_base_uniform, 0);
		rd->draw_list_set_push_constant(draw_list, &raster_push_constant, sizeof(RasterPushConstant));
		rd->draw_list_draw(draw_list, false, 1, p_slice_triangle_count[p_slice] * 3);

		rd->draw_list_end();
	}
	rd->free_rid(raster_pipeline_wire);
	rd->free_rid(raster_pipeline);
	rd->free_rid(framebuffer);
	rd->free_rid(mesh_slice_tex);
}

LightmapperRD::BakeError LightmapperRD::_prepare_oidn_margins(RenderingDevice *p_rd, const Vector<RenderingDevice::Uniform> &p_base_uniforms, RID p_mesh_tex, RID p_normal_tex, RID p_unocclude_tex, const Size2i &p_atlas_size, const Vector<int> &p_slice_seam_count, const Vector<Vector<int>> &p_slice_seam_sources, int p_range, RID p_padded_normal_tex, const std::function<void(int)> &p_prepare_geometry_slice, const std::function<BakeError(int, RID)> &p_process_slice, BakeStepFunc p_step_function, void *p_bake_userdata) {
	Ref<RDShaderFile> shader_file;
	shader_file.instantiate();
	// Compile the material declarations, but create descriptors against this
	// shader: reflection can differ from the geometry raster shader.
	Error error = shader_file->parse_versions_from_text(lm_blendseams_shader_glsl);
	ERR_FAIL_COND_V(error != OK, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	RID shader = p_rd->shader_create_from_spirv(shader_file->get_spirv_stages("margins"));
	ERR_FAIL_COND_V(shader.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	RID margin;
	RID depth;
	RID framebuffer;
	auto cleanup = [&]() {
		if (framebuffer.is_valid()) {
			p_rd->free_rid(framebuffer);
		}
		if (margin.is_valid()) {
			p_rd->free_rid(margin);
		}
		if (depth.is_valid()) {
			p_rd->free_rid(depth);
		}
		// Also frees the dependent pipeline and uniform set.
		p_rd->free_rid(shader);
	};

	RID base_uniform = p_rd->uniform_set_create(p_base_uniforms, shader, 0);
	if (base_uniform.is_null()) {
		cleanup();
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	RD::TextureFormat format;
	format.width = p_atlas_size.width;
	format.height = p_atlas_size.height;
	format.array_layers = 1;
	format.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
	format.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
	format.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT;
	margin = p_rd->texture_create(format, RD::TextureView());
	format.format = RD::DATA_FORMAT_D32_SFLOAT;
	format.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
	depth = p_rd->texture_create(format, RD::TextureView());
	if (margin.is_null() || depth.is_null()) {
		cleanup();
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	Vector<RD::Uniform> uniforms;
	const RID textures[3] = { p_mesh_tex, p_normal_tex, p_unocclude_tex };
	for (int i = 0; i < 3; i++) {
		RD::Uniform uniform;
		uniform.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		uniform.binding = i;
		uniform.append_id(textures[i]);
		uniforms.push_back(uniform);
	}
	RID uniform_set = p_rd->uniform_set_create(uniforms, shader, 1);
	Vector<RID> attachments;
	attachments.push_back(margin);
	attachments.push_back(p_padded_normal_tex);
	attachments.push_back(depth);
	framebuffer = p_rd->framebuffer_create(attachments);
	if (uniform_set.is_null() || framebuffer.is_null()) {
		cleanup();
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}
	RD::PipelineDepthStencilState ds;
	ds.enable_depth_test = true;
	ds.enable_depth_write = true;
	ds.depth_compare_operator = RD::COMPARE_OP_LESS;
	RID pipeline = p_rd->render_pipeline_create(shader, p_rd->framebuffer_get_format(framebuffer), RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(), ds, RD::PipelineColorBlendState::create_disabled(2), 0);
	if (pipeline.is_null()) {
		cleanup();
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	uint32_t offset = 0;
	for (int slice = 0; slice < p_slice_seam_count.size(); slice++) {
		if (p_step_function && p_step_function(0.8, vformat(RTR("Preparing denoiser context %d/%d"), slice + 1, p_slice_seam_count.size()), p_bake_userdata, true)) {
			cleanup();
			return BAKE_ERROR_USER_ABORTED;
		}
		p_prepare_geometry_slice(slice);
		if (p_rd->texture_copy(p_normal_tex, p_padded_normal_tex, Vector3(), Vector3(), Vector3(p_atlas_size.width, p_atlas_size.height, 1), 0, 0, 0, 0) != OK) {
			cleanup();
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		int geometry_slice = slice;
		// Clear only between destinations. Keep depth across all their sources so
		// the closest validated seam wins, and preserve original normal coverage.
		Vector<Color> clear_colors;
		clear_colors.push_back(Color(0, 0, 0, 0));
		clear_colors.push_back(Color(0, 0, 0, 0));
		p_rd->draw_list_begin(framebuffer, RD::DRAW_CLEAR_COLOR_0 | RD::DRAW_CLEAR_DEPTH, clear_colors, 1.0f);
		p_rd->draw_list_end();
		for (int source_slice : p_slice_seam_sources[slice]) {
			if (p_step_function && p_step_function(0.8, vformat(RTR("Preparing denoiser context %d/%d"), slice + 1, p_slice_seam_count.size()), p_bake_userdata, false)) {
				cleanup();
				return BAKE_ERROR_USER_ABORTED;
			}
			if (geometry_slice != source_slice) {
				p_prepare_geometry_slice(source_slice);
				geometry_slice = source_slice;
			}
			RasterSeamsPushConstant params;
			params.base_index = offset;
			params.slice = slice;
			params.pad = source_slice;
			params.blend = p_range;
			RD::DrawListID draw_list = p_rd->draw_list_begin(framebuffer);
			p_rd->draw_list_bind_render_pipeline(draw_list, pipeline);
			p_rd->draw_list_bind_uniform_set(draw_list, base_uniform, 0);
			p_rd->draw_list_bind_uniform_set(draw_list, uniform_set, 1);
			p_rd->draw_list_set_push_constant(draw_list, &params, sizeof(params));
			p_rd->draw_list_draw(draw_list, false, 1, p_slice_seam_count[slice] * 6);
			p_rd->draw_list_end();
		}
		BakeError process_error = p_process_slice(slice, margin);
		if (process_error != BAKE_OK) {
			cleanup();
			return process_error;
		}
		offset += p_slice_seam_count[slice];
	}
	cleanup();
	return BAKE_OK;
}

static Vector<RD::Uniform> dilate_or_denoise_common_uniforms(RID &p_source_light_tex, RID &p_dest_light_tex) {
	Vector<RD::Uniform> uniforms;
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
		u.binding = 0;
		u.append_id(p_dest_light_tex);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.binding = 1;
		u.append_id(p_source_light_tex);
		uniforms.push_back(u);
	}

	return uniforms;
}

LightmapperRD::BakeError LightmapperRD::_dilate(RenderingDevice *rd, Ref<RDShaderFile> &compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &push_constant, RID &source_light_tex, RID &dest_light_tex, const Size2i &atlas_size, int atlas_slices) {
	RID compute_shader_dilate = rd->shader_create_from_spirv(compute_shader->get_spirv_stages("dilate"));
	ERR_FAIL_COND_V(compute_shader_dilate.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES); //internal check, should not happen
	RID pass_base_uniform = rd->uniform_set_create(p_base_uniforms, compute_shader_dilate, 0);
	if (pass_base_uniform.is_null()) {
		rd->free_rid(compute_shader_dilate);
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}
	RID compute_shader_dilate_pipeline = rd->compute_pipeline_create(compute_shader_dilate);
	push_constant.region_ofs[0] = 0;
	push_constant.region_ofs[1] = 0;
	const Vector3i group_size(Math::division_round_up(atlas_size.x, 8), Math::division_round_up(atlas_size.y, 8), 1);
	// Bind whole arrays and select the layer with the push constant: 2D array
	// slice views can only be created for layer 0, which broke SH and multi-slice shadowmask dilation.
	Vector<RD::Uniform> uniforms = dilate_or_denoise_common_uniforms(source_light_tex, dest_light_tex);
	RID uniform_set = rd->uniform_set_create(uniforms, compute_shader_dilate, 1);
	if (uniform_set.is_null()) {
		rd->free_rid(compute_shader_dilate);
		ERR_FAIL_V_MSG(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES, "Lightmap dilation failed to create its uniform set.");
	}
	RD::ComputeListID compute_list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_dilate_pipeline);
	rd->compute_list_bind_uniform_set(compute_list, pass_base_uniform, 0);
	rd->compute_list_bind_uniform_set(compute_list, uniform_set, 1);
	for (int i = 0; i < atlas_slices; i++) {
		push_constant.atlas_slice = i;
		rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
		rd->compute_list_dispatch(compute_list, group_size.x, group_size.y, group_size.z);
	}
	rd->compute_list_end();
	for (int i = 0; i < atlas_slices; i++) {
		// A failed copy silently leaves every lightmap edge undilated.
		if (rd->texture_copy(dest_light_tex, source_light_tex, Vector3(), Vector3(), Vector3(atlas_size.width, atlas_size.height, 1), 0, 0, i, i) != OK) {
			rd->free_rid(compute_shader_dilate);
			ERR_FAIL_V_MSG(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES, "Lightmap dilation failed to copy its result.");
		}
	}
	rd->free_rid(compute_shader_dilate);

#ifdef DEBUG_TEXTURES
	for (int i = 0; i < atlas_slices; i++) {
		Vector<uint8_t> s = rd->texture_get_data(source_light_tex, i);
		Ref<Image> img = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH, s);
		img->convert(Image::FORMAT_RGBA8);
		img->save_png("res://5_dilated_" + itos(i) + ".png");
	}
#endif
	return BAKE_OK;
}

LightmapperRD::BakeError LightmapperRD::_pad_oidn_slice(RenderingDevice *p_rd, Ref<RDShaderFile> &p_compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &p_push_constant, RID p_source_tex, RID p_dest_tex, RID p_margin_tex, RID p_mesh_tex, const Size2i &p_atlas_size, uint32_t p_source_slice, uint32_t p_dest_slice, uint32_t p_geometry_slice, uint32_t p_coefficient_count) {
	// Other destinations still read the original source coefficient.
	ERR_FAIL_COND_V(p_source_tex == p_dest_tex, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	Vector<RD::Uniform> uniforms = dilate_or_denoise_common_uniforms(p_source_tex, p_dest_tex);
	const RID guide_textures[2] = { p_margin_tex, p_mesh_tex };
	for (int i = 0; i < 2; i++) {
		RD::Uniform uniform;
		uniform.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		uniform.binding = 2 + i;
		uniform.append_id(guide_textures[i]);
		uniforms.push_back(uniform);
	}

	RID shader = p_rd->shader_create_from_spirv(p_compute_shader->get_spirv_stages(p_rd->texture_get_format(p_dest_tex).format == RD::DATA_FORMAT_R8G8B8A8_UNORM ? "pad_oidn_shadowmask" : "pad_oidn"));
	ERR_FAIL_COND_V(shader.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	RID pass_base_uniform = p_rd->uniform_set_create(p_base_uniforms, shader, 0);
	if (pass_base_uniform.is_null()) {
		p_rd->free_rid(shader);
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}
	RID pipeline = p_rd->compute_pipeline_create(shader);
	RID uniform_set = p_rd->uniform_set_create(uniforms, shader, 1);
	if (pipeline.is_null() || uniform_set.is_null()) {
		p_rd->free_rid(shader);
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}
	const uint32_t previous_ray_to = p_push_constant.ray_to;
	p_push_constant.ray_to = p_coefficient_count;
	p_push_constant.atlas_slice = p_source_slice;
	p_push_constant.output_slice = p_dest_slice;
	p_push_constant.geometry_slice = p_geometry_slice;
	p_push_constant.material_slice = p_source_slice % p_coefficient_count;
	p_push_constant.region_ofs[0] = 0;
	p_push_constant.region_ofs[1] = 0;
	const Vector3i group_size(Math::division_round_up(p_atlas_size.x, 8), Math::division_round_up(p_atlas_size.y, 8), 1);

	RD::ComputeListID compute_list = p_rd->compute_list_begin();
	p_rd->compute_list_bind_compute_pipeline(compute_list, pipeline);
	p_rd->compute_list_bind_uniform_set(compute_list, pass_base_uniform, 0);
	p_rd->compute_list_bind_uniform_set(compute_list, uniform_set, 1);
	p_rd->compute_list_set_push_constant(compute_list, &p_push_constant, sizeof(PushConstant));
	p_rd->compute_list_dispatch(compute_list, group_size.x, group_size.y, group_size.z);
	p_rd->compute_list_end();
	p_push_constant.ray_to = previous_ray_to;
	p_rd->free_rid(shader);
	return BAKE_OK;
}

LightmapperRD::BakeError LightmapperRD::_pack_l1(RenderingDevice *rd, Ref<RDShaderFile> &compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &push_constant, RID &source_light_tex, RID &dest_light_tex, const Size2i &atlas_size, int atlas_slices) {
	RID compute_shader_pack = rd->shader_create_from_spirv(compute_shader->get_spirv_stages("pack_coeffs"));
	ERR_FAIL_COND_V(compute_shader_pack.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES); //internal check, should not happen
	RID pass_base_uniform = rd->uniform_set_create(p_base_uniforms, compute_shader_pack, 0);
	if (pass_base_uniform.is_null()) {
		rd->free_rid(compute_shader_pack);
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}
	RID compute_shader_pack_pipeline = rd->compute_pipeline_create(compute_shader_pack);
	push_constant.region_ofs[0] = 0;
	push_constant.region_ofs[1] = 0;
	const Vector3i group_size(Math::division_round_up(atlas_size.x, 8), Math::division_round_up(atlas_size.y, 8), 1);

	for (int i = 0; i < atlas_slices; i++) {
		RID source_slice = rd->texture_create_shared_from_slice(RD::TextureView(), source_light_tex, i * 4, 0, 1, RD::TEXTURE_SLICE_2D_ARRAY, 4);
		Vector<RD::Uniform> uniforms = dilate_or_denoise_common_uniforms(source_slice, dest_light_tex);
		RID uniform_set = rd->uniform_set_create(uniforms, compute_shader_pack, 1);
		RD::ComputeListID compute_list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_pack_pipeline);
		rd->compute_list_bind_uniform_set(compute_list, pass_base_uniform, 0);
		rd->compute_list_bind_uniform_set(compute_list, uniform_set, 1);
		push_constant.atlas_slice = 0;
		rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
		rd->compute_list_dispatch(compute_list, group_size.x, group_size.y, group_size.z);
		rd->compute_list_end();
		for (int coefficient = 0; coefficient < 4; coefficient++) {
			rd->texture_copy(dest_light_tex, source_light_tex, Vector3(), Vector3(), Vector3(atlas_size.width, atlas_size.height, 1), 0, 0, coefficient, i * 4 + coefficient);
		}
		rd->free_rid(uniform_set);
		rd->free_rid(source_slice);
	}
	rd->free_rid(compute_shader_pack);

	return BAKE_OK;
}

Error LightmapperRD::_store_pfm(const Vector<uint8_t> &p_data, const Size2i &p_atlas_size, const String &p_name, bool p_shadowmask) {
	Ref<Image> img = Image::create_from_data(p_atlas_size.width, p_atlas_size.height, false, p_shadowmask ? Image::FORMAT_RGBA8 : Image::FORMAT_RGBAH, p_data);
	ERR_FAIL_COND_V(img.is_null() || img->is_empty(), ERR_INVALID_DATA);
	img->convert(Image::FORMAT_RGBF);
	Vector<uint8_t> data_float = img->get_data();

	Error err = OK;
	Ref<FileAccess> file = FileAccess::open(p_name, FileAccess::WRITE, &err);
	ERR_FAIL_COND_V_MSG(err, err, vformat("Can't save PFN at path: '%s'.", p_name));
	file->store_line("PF");
	file->store_line(vformat("%d %d", img->get_width(), img->get_height()));
	file->store_line("-1.0");
	ERR_FAIL_COND_V(!file->store_buffer(data_float), ERR_FILE_CANT_WRITE);
	file->close();

	return OK;
}

Ref<Image> LightmapperRD::_read_pfm(const String &p_name, bool p_shadowmask) {
	Error err = OK;
	Ref<FileAccess> file = FileAccess::open(p_name, FileAccess::READ, &err);
	ERR_FAIL_COND_V_MSG(err, Ref<Image>(), vformat("Can't load PFM at path: '%s'.", p_name));
	ERR_FAIL_COND_V(file->get_line() != "PF", Ref<Image>());

	Vector<String> new_size = file->get_line().split(" ");
	ERR_FAIL_COND_V(new_size.size() != 2, Ref<Image>());
	int new_width = new_size[0].to_int();
	int new_height = new_size[1].to_int();

	float endian = file->get_line().to_float();
	Vector<uint8_t> new_data = file->get_buffer(file->get_length() - file->get_position());
	file->close();

	if (unlikely(endian > 0.0)) {
		uint32_t count = new_data.size() / 4;
		uint16_t *dst = (uint16_t *)new_data.ptrw();
		for (uint32_t j = 0; j < count; j++) {
			dst[j * 4] = BSWAP32(dst[j * 4]);
		}
	}
	Ref<Image> img = Image::create_from_data(new_width, new_height, false, Image::FORMAT_RGBF, new_data);
	ERR_FAIL_COND_V(img.is_null() || img->is_empty(), Ref<Image>());
	img->convert(p_shadowmask ? Image::FORMAT_RGBA8 : Image::FORMAT_RGBAH);
	return img;
}

static bool _oidn_error_is_out_of_memory(const String &p_error) {
	const String error = p_error.to_lower().replace("_", " ").replace("-", " ");
	static constexpr const char *patterns[] = {
		"out of memory",
		"outofmemory",
		"not enough memory",
		"insufficient memory",
		"memory exhausted",
		"memory allocation",
		"failed to allocate",
		"allocation failed",
		"cannot allocate",
	};
	for (const char *pattern : patterns) {
		if (error.contains(pattern)) {
			return true;
		}
	}
	return false;
}

LightmapperRD::BakeError LightmapperRD::_denoise_oidn(const String &p_light_path, const String &p_normal_path, const Size2i &p_atlas_size, int p_atlas_slices, bool p_bake_sh, bool p_shadowmask, const String &p_exe, const String &p_device, BakeStepFunc p_step_function, void *p_bake_userdata, int p_max_memory_mb) {
	Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);

	// The command-line utility accepts only one image. Load the library from the
	// same OIDN installation and reuse one device, filter and set of buffers for
	// the complete batch. If the library is unavailable, retain the CLI fallback.
	struct OIDNBatchAPI {
		void *library = nullptr;
		void *(*new_device)(int) = nullptr;
		void (*commit_device)(void *) = nullptr;
		int (*get_device_error)(void *, const char **) = nullptr;
		void (*release_device)(void *) = nullptr;
		void *(*new_buffer)(void *, size_t) = nullptr;
		void (*write_buffer)(void *, size_t, size_t, const void *) = nullptr;
		void (*read_buffer)(void *, size_t, size_t, void *) = nullptr;
		void (*release_buffer)(void *) = nullptr;
		void *(*new_filter)(void *, const char *) = nullptr;
		void (*set_filter_image)(void *, const char *, void *, int, size_t, size_t, size_t, size_t, size_t) = nullptr;
		void (*set_filter_bool)(void *, const char *, bool) = nullptr;
		void (*set_filter_int)(void *, const char *, int) = nullptr;
		void (*commit_filter)(void *) = nullptr;
		void (*execute_filter)(void *) = nullptr;
		void (*release_filter)(void *) = nullptr;

		~OIDNBatchAPI() {
			if (library != nullptr) {
				OS::get_singleton()->close_dynamic_library(library);
			}
		}
	} api;

	Vector<String> library_candidates;
	const String oidn_root = p_exe.get_base_dir().get_base_dir();
#ifdef WINDOWS_ENABLED
	library_candidates.push_back(p_exe.get_base_dir().path_join("OpenImageDenoise.dll"));
#elif defined(MACOS_ENABLED)
	library_candidates.push_back(oidn_root.path_join("lib/libOpenImageDenoise.2.dylib"));
	library_candidates.push_back(oidn_root.path_join("lib/libOpenImageDenoise.dylib"));
#else
	library_candidates.push_back(oidn_root.path_join("lib/libOpenImageDenoise.so.2"));
	library_candidates.push_back(oidn_root.path_join("lib/libOpenImageDenoise.so"));
#endif
	for (const String &library_path : library_candidates) {
		if (FileAccess::exists(library_path) && OS::get_singleton()->open_dynamic_library(library_path, api.library) == OK) {
			break;
		}
	}

	auto load_symbol = [&](const char *p_name, auto &r_function) -> bool {
		void *symbol = nullptr;
		if (api.library == nullptr || OS::get_singleton()->get_dynamic_library_symbol_handle(api.library, p_name, symbol) != OK) {
			return false;
		}
		r_function = reinterpret_cast<std::remove_reference_t<decltype(r_function)>>(symbol);
		return true;
	};
	const bool batch_api_available =
			load_symbol("oidnNewDevice", api.new_device) &&
			load_symbol("oidnCommitDevice", api.commit_device) &&
			load_symbol("oidnGetDeviceError", api.get_device_error) &&
			load_symbol("oidnReleaseDevice", api.release_device) &&
			load_symbol("oidnNewBuffer", api.new_buffer) &&
			load_symbol("oidnWriteBuffer", api.write_buffer) &&
			load_symbol("oidnReadBuffer", api.read_buffer) &&
			load_symbol("oidnReleaseBuffer", api.release_buffer) &&
			load_symbol("oidnNewFilter", api.new_filter) &&
			load_symbol("oidnSetFilterImage", api.set_filter_image) &&
			load_symbol("oidnSetFilterBool", api.set_filter_bool) &&
			load_symbol("oidnSetFilterInt", api.set_filter_int) &&
			load_symbol("oidnCommitFilter", api.commit_filter) &&
			load_symbol("oidnExecuteFilter", api.execute_filter) &&
			load_symbol("oidnReleaseFilter", api.release_filter);

	if (batch_api_available) {
		int device_type = 0;
		if (p_device == "cpu") {
			device_type = 1;
		} else if (p_device == "sycl") {
			device_type = 2;
		} else if (p_device == "cuda") {
			device_type = 3;
		} else if (p_device == "hip") {
			device_type = 4;
		} else if (p_device == "metal") {
			device_type = 5;
		}

		void *device = api.new_device(device_type);
		if (device != nullptr) {
			api.commit_device(device);
		}
		const int64_t pixel_count = int64_t(p_atlas_size.width) * p_atlas_size.height;
		const size_t image_bytes = size_t(pixel_count) * 3 * sizeof(float);
		void *color_buffer = device != nullptr ? api.new_buffer(device, image_bytes) : nullptr;
		void *normal_buffer = device != nullptr ? api.new_buffer(device, image_bytes) : nullptr;
		void *output_buffer = device != nullptr ? api.new_buffer(device, image_bytes) : nullptr;
		void *filter = device != nullptr ? api.new_filter(device, "RTLightmap") : nullptr;
		bool batch_ok = device != nullptr && color_buffer != nullptr && normal_buffer != nullptr && output_buffer != nullptr && filter != nullptr;
		String batch_error;
		if (batch_ok) {
			constexpr int OIDN_FORMAT_FLOAT3 = 3;
			api.set_filter_image(filter, "color", color_buffer, OIDN_FORMAT_FLOAT3, p_atlas_size.width, p_atlas_size.height, 0, 0, 0);
			api.set_filter_image(filter, "normal", normal_buffer, OIDN_FORMAT_FLOAT3, p_atlas_size.width, p_atlas_size.height, 0, 0, 0);
			api.set_filter_image(filter, "output", output_buffer, OIDN_FORMAT_FLOAT3, p_atlas_size.width, p_atlas_size.height, 0, 0, 0);
			api.set_filter_bool(filter, "hdr", !p_shadowmask);
			if (p_max_memory_mb > 0) {
				// OIDN splits the image into overlapping tiles to stay under this scratch budget.
				api.set_filter_int(filter, "maxMemoryMB", p_max_memory_mb);
			}
			api.commit_filter(filter);
			const char *error_message = nullptr;
			batch_ok = api.get_device_error(device, &error_message) == 0;
			if (!batch_ok && error_message != nullptr) {
				batch_error = error_message;
			}
		} else if (device != nullptr) {
			const char *error_message = nullptr;
			api.get_device_error(device, &error_message);
			if (error_message != nullptr) {
				batch_error = error_message;
			}
		}

		// L1 coefficients are not radiance, OIDN has a dedicated mode for normalized directional coefficients in [-1, 1].
		// If it can't be created, those layers fall back to the HDR filter as before.
		void *directional_filter = nullptr;
		if (batch_ok && p_bake_sh && !p_shadowmask) {
			directional_filter = api.new_filter(device, "RTLightmap");
			if (directional_filter != nullptr) {
				constexpr int OIDN_FORMAT_FLOAT3 = 3;
				api.set_filter_image(directional_filter, "color", color_buffer, OIDN_FORMAT_FLOAT3, p_atlas_size.width, p_atlas_size.height, 0, 0, 0);
				api.set_filter_image(directional_filter, "output", output_buffer, OIDN_FORMAT_FLOAT3, p_atlas_size.width, p_atlas_size.height, 0, 0, 0);
				api.set_filter_bool(directional_filter, "directional", true);
				if (p_max_memory_mb > 0) {
					api.set_filter_int(directional_filter, "maxMemoryMB", p_max_memory_mb);
				}
				api.commit_filter(directional_filter);
				const char *error_message = nullptr;
				if (api.get_device_error(device, &error_message) != 0) {
					WARN_PRINT(vformat("OIDN directional lightmap filter unavailable, denoising L1 as HDR: %s", error_message != nullptr ? error_message : "unknown error"));
					api.release_filter(directional_filter);
					directional_filter = nullptr;
				}
			}
		}

		Vector<float> color_data;
		Vector<float> normal_data;
		Vector<float> output_data;
		color_data.resize(pixel_count * 3);
		normal_data.resize(pixel_count * 3);
		output_data.resize(pixel_count * 3);
		const int coefficient_count = p_bake_sh ? 4 : 1;
		bool batch_aborted = false;
		struct OIDNBackup {
			String path;
			int image_index = 0;
		};
		Vector<OIDNBackup> backups;
		auto remove_backups = [&]() {
			for (const OIDNBackup &backup : backups) {
				DirAccess::remove_absolute(backup.path);
			}
			backups.clear();
		};
		auto restore_backups = [&]() -> bool {
			for (const OIDNBackup &backup : backups) {
				Ref<FileAccess> output = FileAccess::open(p_light_path + itos(backup.image_index), FileAccess::WRITE);
				if (output.is_null() || !output->store_buffer(FileAccess::get_file_as_bytes(backup.path))) {
					return false;
				}
			}
			return true;
		};
		for (int slice = 0; slice < p_atlas_slices && batch_ok; slice++) {
			const Vector<uint8_t> normal_raw = FileAccess::get_file_as_bytes(p_normal_path + itos(slice));
			if (normal_raw.size() != pixel_count * 8) {
				batch_ok = false;
				break;
			}
			const uint16_t *normal_half = reinterpret_cast<const uint16_t *>(normal_raw.ptr());
			for (int64_t pixel = 0; pixel < pixel_count; pixel++) {
				for (int component = 0; component < 3; component++) {
					normal_data.write[pixel * 3 + component] = Math::half_to_float(normal_half[pixel * 4 + component]);
				}
			}
			api.write_buffer(normal_buffer, 0, image_bytes, normal_data.ptr());

			for (int coefficient = 0; coefficient < coefficient_count && batch_ok; coefficient++) {
				const int index = slice * coefficient_count + coefficient;
				const bool directional = coefficient > 0 && directional_filter != nullptr;
				if (p_step_function && p_step_function(0.8, vformat(RTR("Denoising %s image %d/%d"), p_shadowmask ? "shadowmask" : "lightmap", index + 1, p_atlas_slices * coefficient_count), p_bake_userdata, true)) {
					batch_aborted = true;
					batch_ok = false;
					break;
				}
				Vector<uint8_t> old_data = FileAccess::get_file_as_bytes(p_light_path + itos(index));
				const int component_size = p_shadowmask ? 1 : 2;
				if (old_data.size() != pixel_count * 4 * component_size) {
					batch_ok = false;
					break;
				}
				if (p_device != "cpu") {
					const String backup_path = EditorPaths::get_singleton()->get_cache_dir().path_join(vformat("oidn_gpu_backup_%d_%d", OS::get_singleton()->get_process_id(), index));
					Ref<FileAccess> backup = FileAccess::open(backup_path, FileAccess::WRITE);
					if (backup.is_null() || !backup->store_buffer(old_data)) {
						batch_ok = false;
						break;
					}
					backups.push_back({ backup_path, index });
				}
				if (p_shadowmask) {
					const uint8_t *source = old_data.ptr();
					for (int64_t pixel = 0; pixel < pixel_count; pixel++) {
						for (int component = 0; component < 3; component++) {
							color_data.write[pixel * 3 + component] = source[pixel * 4 + component] / 255.0f;
						}
					}
				} else {
					const uint16_t *source = reinterpret_cast<const uint16_t *>(old_data.ptr());
					for (int64_t pixel = 0; pixel < pixel_count; pixel++) {
						for (int component = 0; component < 3; component++) {
							const float value = Math::half_to_float(source[pixel * 4 + component]);
							// Packed L1 is stored as 0.5 + L1 / (8 * L0), remap to [-1, 1].
							color_data.write[pixel * 3 + component] = directional ? value * 2.0f - 1.0f : value;
						}
					}
				}
				api.write_buffer(color_buffer, 0, image_bytes, color_data.ptr());
				api.execute_filter(directional ? directional_filter : filter);
				const char *error_message = nullptr;
				if (api.get_device_error(device, &error_message) != 0) {
					batch_error = error_message != nullptr ? error_message : "unknown error";
					batch_ok = false;
					break;
				}
				api.read_buffer(output_buffer, 0, image_bytes, output_data.ptrw());
				if (p_shadowmask) {
					uint8_t *destination = old_data.ptrw();
					for (int64_t pixel = 0; pixel < pixel_count; pixel++) {
						for (int component = 0; component < 3; component++) {
							destination[pixel * 4 + component] = uint8_t(CLAMP(output_data[pixel * 3 + component] * 255.0f, 0.0f, 255.0f));
						}
					}
				} else {
					uint16_t *destination = reinterpret_cast<uint16_t *>(old_data.ptrw());
					for (int64_t pixel = 0; pixel < pixel_count; pixel++) {
						for (int component = 0; component < 3; component++) {
							const float value = output_data[pixel * 3 + component];
							destination[pixel * 4 + component] = Math::make_half_float(directional ? CLAMP(value * 0.5f + 0.5f, 0.0f, 1.0f) : value);
						}
					}
				}
				Ref<FileAccess> output = FileAccess::open(p_light_path + itos(index), FileAccess::WRITE);
				batch_ok = output.is_valid() && output->store_buffer(old_data);
			}
		}

		if (filter != nullptr) {
			api.release_filter(filter);
		}
		if (directional_filter != nullptr) {
			api.release_filter(directional_filter);
		}
		if (color_buffer != nullptr) {
			api.release_buffer(color_buffer);
		}
		if (normal_buffer != nullptr) {
			api.release_buffer(normal_buffer);
		}
		if (output_buffer != nullptr) {
			api.release_buffer(output_buffer);
		}
		if (device != nullptr) {
			api.release_device(device);
		}
		if (batch_ok) {
			remove_backups();
			return BAKE_OK;
		}
		const bool restored = restore_backups();
		remove_backups();
		if (!restored) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		if (!batch_aborted && p_device != "cpu" && _oidn_error_is_out_of_memory(batch_error)) {
			// Tiling on the GPU is still much faster than the CPU, so shrink the budget first.
			constexpr int MIN_GPU_MEMORY_MB = 128;
			const int next_memory_mb = p_max_memory_mb > 0 ? p_max_memory_mb / 2 : 1024;
			if (next_memory_mb >= MIN_GPU_MEMORY_MB) {
				WARN_PRINT(vformat("OIDN ran out of memory on device '%s'; retrying with a %d MB tiled budget.", p_device, next_memory_mb));
				return _denoise_oidn(p_light_path, p_normal_path, p_atlas_size, p_atlas_slices, p_bake_sh, p_shadowmask, p_exe, p_device, p_step_function, p_bake_userdata, next_memory_mb);
			}
			WARN_PRINT(vformat("OIDN ran out of memory on device '%s'; retrying the denoise batch on CPU.", p_device));
			return _denoise_oidn(p_light_path, p_normal_path, p_atlas_size, p_atlas_slices, p_bake_sh, p_shadowmask, p_exe, "cpu", p_step_function, p_bake_userdata);
		}
		if (!batch_aborted && !batch_error.is_empty()) {
			ERR_PRINT(vformat("OIDN batch denoiser failed: %s", batch_error));
		}
		return batch_aborted ? BAKE_ERROR_USER_ABORTED : BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	WARN_PRINT("OIDN library API could not be loaded; falling back to one oidnDenoise process per image.");

	for (int i = 0; i < p_atlas_slices; i++) {
		String fname_norm_in = EditorPaths::get_singleton()->get_cache_dir().path_join(vformat("temp_norm_%d.pfm", i));
		Error store_error = _store_pfm(FileAccess::get_file_as_bytes(p_normal_path + itos(i)), p_atlas_size, fname_norm_in, false);
		if (store_error != OK) {
			da->remove(fname_norm_in);
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}

		for (int j = 0; j < (p_bake_sh ? 4 : 1); j++) {
			int index = i * (p_bake_sh ? 4 : 1) + j;
			String fname_light_in = EditorPaths::get_singleton()->get_cache_dir().path_join(vformat("temp_light_%d.pfm", index));
			String fname_out = EditorPaths::get_singleton()->get_cache_dir().path_join(vformat("temp_denoised_%d.pfm", index));

			if (p_step_function && p_step_function(0.8, vformat(RTR("Denoising %s image %d/%d"), p_shadowmask ? "shadowmask" : "lightmap", index + 1, p_atlas_slices * (p_bake_sh ? 4 : 1)), p_bake_userdata, true)) {
				da->remove(fname_norm_in);
				return BAKE_ERROR_USER_ABORTED;
			}
			store_error = _store_pfm(FileAccess::get_file_as_bytes(p_light_path + itos(index)), p_atlas_size, fname_light_in, p_shadowmask);
			if (store_error != OK) {
				da->remove(fname_light_in);
				da->remove(fname_norm_in);
				return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
			// shortcut: the per-image CLI fallback still denoises L1 as HDR, only the library path uses directional mode.
			auto run_oidn = [&](const String &p_run_device, String &r_output, int &r_exitcode) {
				List<String> args;
				args.push_back("--device");
				args.push_back(p_run_device);
				args.push_back("--filter");
				args.push_back("RTLightmap");
				args.push_back(p_shadowmask ? "--ldr" : "--hdr");
				args.push_back(fname_light_in);
				args.push_back("--nrm");
				args.push_back(fname_norm_in);
				args.push_back("--output");
				args.push_back(fname_out);
				return OS::get_singleton()->execute(p_exe, args, &r_output, &r_exitcode, true);
			};

			String str;
			int exitcode = 0;
			Error err = run_oidn(p_device, str, exitcode);
			if ((err != OK || exitcode != 0) && p_device != "cpu" && _oidn_error_is_out_of_memory(str)) {
				WARN_PRINT(vformat("OIDN ran out of memory on device '%s'; retrying image %d on CPU.", p_device, index + 1));
				da->remove(fname_out);
				str.clear();
				exitcode = 0;
				err = run_oidn("cpu", str, exitcode);
			}

			da->remove(fname_light_in);

			if (err != OK || exitcode != 0) {
				da->remove(fname_out);
				da->remove(fname_norm_in);
				ERR_FAIL_V_MSG(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES, vformat("OIDN denoiser failed, return code: %d. Output: %s", exitcode, str.strip_edges()));
			}

			Ref<Image> img = _read_pfm(fname_out, p_shadowmask);
			da->remove(fname_out);

			if (img.is_null() || img->is_empty()) {
				da->remove(fname_norm_in);
				ERR_FAIL_V(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			}

			Vector<uint8_t> old_data = FileAccess::get_file_as_bytes(p_light_path + itos(index));
			Vector<uint8_t> new_data = img->get_data();
			if (img->get_size() != p_atlas_size || new_data.size() != old_data.size()) {
				da->remove(fname_norm_in);
				ERR_FAIL_V(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			}
			img.unref(); // Avoid copy on write.

			// Preserve coverage, including the byte-sized shadowmask alpha.
			const int component_size = p_shadowmask ? 1 : 2;
			const uint8_t *src = old_data.ptr();
			uint8_t *dst = new_data.ptrw();
			for (int64_t k = 0; k < new_data.size(); k += 4 * component_size) {
				memcpy(dst + k + 3 * component_size, src + k + 3 * component_size, component_size);
			}
			Ref<FileAccess> output = FileAccess::open(p_light_path + itos(index), FileAccess::WRITE);
			if (output.is_null() || !output->store_buffer(new_data)) {
				da->remove(fname_norm_in);
				ERR_FAIL_V(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
			}
		}
		da->remove(fname_norm_in);
	}
	return BAKE_OK;
}

LightmapperRD::BakeError LightmapperRD::_denoise_slice(RenderingDevice *p_rd, Ref<RDShaderFile> &p_compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &p_push_constant, RID p_source_light_tex, RID p_source_normal_tex, RID p_dest_light_tex, RID p_unocclude_tex, float p_denoiser_strength, int p_denoiser_range, const Size2i &p_atlas_size, int p_atlas_slice, int p_material_slice, int p_atlas_slices, bool p_bake_sh, BakeStepFunc p_step_function, void *p_bake_userdata) {
	RID denoise_params_buffer = p_rd->uniform_buffer_create(sizeof(DenoiseParams));
	DenoiseParams denoise_params;
	denoise_params.spatial_bandwidth = 5.0f;
	denoise_params.light_bandwidth = p_denoiser_strength;
	denoise_params.albedo_bandwidth = 1.0f;
	denoise_params.normal_bandwidth = 0.1f;
	denoise_params.filter_strength = 10.0f;
	denoise_params.half_search_window = p_denoiser_range;
	denoise_params.slice_count = p_bake_sh ? 4 : 1;
	p_rd->buffer_update(denoise_params_buffer, 0, sizeof(DenoiseParams), &denoise_params);

	const uint32_t coefficient_count = p_bake_sh ? 4 : 1;
	RID source_slice = p_rd->texture_create_shared_from_slice(RD::TextureView(), p_source_light_tex, p_atlas_slice * coefficient_count, 0, 1, RD::TEXTURE_SLICE_2D_ARRAY, coefficient_count);
	RID dest_slice = p_rd->texture_create_shared_from_slice(RD::TextureView(), p_dest_light_tex, 0, 0, 1, RD::TEXTURE_SLICE_2D_ARRAY, coefficient_count);
	Vector<RD::Uniform> uniforms = dilate_or_denoise_common_uniforms(source_slice, dest_slice);
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.binding = 2;
		u.append_id(p_source_normal_tex);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
		u.binding = 3;
		u.append_id(p_unocclude_tex);
		uniforms.push_back(u);
	}
	{
		RD::Uniform u;
		u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
		u.binding = 4;
		u.append_id(denoise_params_buffer);
		uniforms.push_back(u);
	}

	RID compute_shader_denoise = p_rd->shader_create_from_spirv(p_compute_shader->get_spirv_stages("denoise"));
	ERR_FAIL_COND_V(compute_shader_denoise.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	RID pass_base_uniform = p_rd->uniform_set_create(p_base_uniforms, compute_shader_denoise, 0);
	if (pass_base_uniform.is_null()) {
		p_rd->free_rid(compute_shader_denoise);
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	RID compute_shader_denoise_pipeline = p_rd->compute_pipeline_create(compute_shader_denoise);
	RID denoise_uniform_set = p_rd->uniform_set_create(uniforms, compute_shader_denoise, 1);

	// We denoise in fixed size regions and synchronize execution to avoid GPU timeouts.
	// We use a region with 1/4 the amount of pixels if we're denoising SH lightmaps, as
	// all four of them are denoised in the shader in one dispatch.
	const int user_region_size = Math::nearest_power_of_2_templated(int(GLOBAL_GET("rendering/lightmapping/bake_performance/region_size")));
	const int max_region_size = p_bake_sh ? user_region_size / 2 : user_region_size;
	int x_regions = Math::division_round_up(p_atlas_size.width, max_region_size);
	int y_regions = Math::division_round_up(p_atlas_size.height, max_region_size);
	{
		p_push_constant.atlas_slice = 0;
		p_push_constant.geometry_slice = 0;
		p_push_constant.material_slice = p_material_slice;

		for (int i = 0; i < x_regions; i++) {
			for (int j = 0; j < y_regions; j++) {
				int x = i * max_region_size;
				int y = j * max_region_size;
				int w = MIN((i + 1) * max_region_size, p_atlas_size.width) - x;
				int h = MIN((j + 1) * max_region_size, p_atlas_size.height) - y;
				p_push_constant.region_ofs[0] = x;
				p_push_constant.region_ofs[1] = y;

				RD::ComputeListID compute_list = p_rd->compute_list_begin();
				p_rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_denoise_pipeline);
				p_rd->compute_list_bind_uniform_set(compute_list, pass_base_uniform, 0);
				p_rd->compute_list_bind_uniform_set(compute_list, denoise_uniform_set, 1);
				p_rd->compute_list_set_push_constant(compute_list, &p_push_constant, sizeof(PushConstant));
				p_rd->compute_list_dispatch(compute_list, Math::division_round_up(w, 8), Math::division_round_up(h, 8), 1);
				p_rd->compute_list_end();

				p_rd->submit();
				p_rd->sync();
			}
		}
		if (p_step_function) {
			int percent = (p_atlas_slice + 1) * 100 / p_atlas_slices;
			float p = float(p_atlas_slice) / p_atlas_slices * 0.1;
			if (p_step_function(0.8 + p, vformat(RTR("Denoising %d%%"), percent), p_bake_userdata, false)) {
				return BAKE_ERROR_USER_ABORTED;
			}
		}
	}
	for (uint32_t coefficient = 0; coefficient < coefficient_count; coefficient++) {
		p_rd->texture_copy(p_dest_light_tex, p_source_light_tex, Vector3(), Vector3(), Vector3(p_atlas_size.width, p_atlas_size.height, 1), 0, 0, coefficient, p_atlas_slice * coefficient_count + coefficient);
	}

	p_rd->free_rid(compute_shader_denoise);
	p_rd->free_rid(denoise_params_buffer);
	p_rd->free_rid(source_slice);
	p_rd->free_rid(dest_slice);

	return BAKE_OK;
}

LightmapperRD::BakeError LightmapperRD::bake(BakeQuality p_quality, bool p_use_denoiser, float p_denoiser_strength, int p_denoiser_range, int p_bounces, float p_bounce_indirect_energy, float p_bias, bool p_bake_ao, float p_ao_distance, float p_ao_strength, float p_ao_power, float p_ao_contact_distance, float p_ao_contact_strength, int p_ao_samples, int p_max_texture_size, bool p_bake_sh, bool p_bake_shadowmask, bool p_texture_for_bounces, const Ref<Image> &p_environment_panorama, const Basis &p_environment_transform, BakeStepFunc p_step_function, void *p_bake_userdata, float p_exposure_normalization, float p_environment_exposure_multiplier, float p_supersampling_factor, bool p_bake_lightmaps, float p_indirect_sample_clamp) {
	if (!p_bake_lightmaps) {
		p_use_denoiser = false;
		p_bake_ao = false;
		p_bake_sh = false;
		p_bake_shadowmask = false;
	}
	int denoiser = GLOBAL_GET("rendering/lightmapping/denoising/denoiser");
	String oidn_path = EDITOR_GET("filesystem/tools/oidn/oidn_denoise_path");
	static const char *oidn_devices[] = { "default", "cpu", "sycl", "cuda", "hip", "metal" };
	int oidn_device_index = GLOBAL_GET("rendering/lightmapping/denoising/oidn_device");
	String oidn_device = oidn_devices[CLAMP(oidn_device_index, 0, 5)];

	if (p_use_denoiser && denoiser == 1) {
		// OIDN (external).
		Ref<DirAccess> da = DirAccess::create(DirAccess::ACCESS_FILESYSTEM);

		if (da->dir_exists(oidn_path)) {
			if (OS::get_singleton()->get_name() == "Windows") {
				oidn_path = oidn_path.path_join("oidnDenoise.exe");
			} else {
				oidn_path = oidn_path.path_join("oidnDenoise");
			}
		}
		ERR_FAIL_COND_V_MSG(oidn_path.is_empty() || !da->file_exists(oidn_path), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES, "OIDN denoiser is selected in the project settings, but no or invalid OIDN executable path is configured in the editor settings.");
	}

	if (p_step_function) {
		p_step_function(0.0, RTR("Begin Bake"), p_bake_userdata, true);
	}
	lightmap_textures.clear();
	shadowmask_textures.clear();
	const int requested_grid_size = CLAMP(int(GLOBAL_GET("rendering/lightmapping/bake_performance/acceleration_grid_size")), 64, 256);
	const int grid_size = Math::nearest_power_of_2_templated(requested_grid_size);
	RenderingContextDriver *rcd = nullptr;
	RenderingDevice *rd = _create_lightmapper_device(rcd);
	BakeDeviceGuard bake_device_guard{ &rd, &rcd };
	ERR_FAIL_NULL_V(rd, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
	Error err;

	/* STEP 1: Fetch material textures and compute the bounds */

	AABB bounds;
	Size2i atlas_size;
	int atlas_slices;
	RID albedo_array_tex;
	RID emission_array_tex;

	const int device_max_texture_size = rd->limit_get(RD::LIMIT_MAX_TEXTURE_SIZE_2D);
	// Without a denoiser, mesh padding only has to cover bilinear/bicubic filtering.
	BakeError bake_error = _blit_meshes_into_atlas(rd, albedo_array_tex, emission_array_tex, p_max_texture_size, device_max_texture_size, p_use_denoiser ? p_denoiser_range : 0, p_use_denoiser && denoiser == 1, bounds, atlas_size, atlas_slices, p_supersampling_factor, p_step_function, p_bake_userdata);
	if (bake_error != BAKE_OK) {
		return bake_error;
	}

	// Find any directional light suitable for shadowmasking.
	if (p_bake_shadowmask) {
		bool found = false;
		for (int i = 0; i < lights.size(); i++) {
			if (lights[i].type == LightType::LIGHT_TYPE_DIRECTIONAL && !lights[i].static_bake) {
				found = true;
				break;
			}
		}

		if (!found) {
			p_bake_shadowmask = false;
			WARN_PRINT("Shadowmask disabled: no directional light with their bake mode set to dynamic exists.");
		}
	}


#ifdef DEBUG_TEXTURES
	if (area_light_atlas.mipmap_count > 1) {
		int64_t mip0size = 4 * area_light_atlas.size.width * area_light_atlas.size.height;
		int64_t start = 0;
		int64_t end = mip0size;
		for (int m = 0; m < area_light_atlas.mipmap_count; m++) {
			Ref<Image> img = Image::create_from_data(area_light_atlas.size.width / pow(2, m), area_light_atlas.size.height / pow(2, m), false, Image::FORMAT_RGBA8, area_light_atlas.atlas_data.slice(start, end));
			img->save_png("res://0_area_light_atlas_m" + itos(m) + ".png");
			start += mip0size / pow(4, m);
			end += mip0size / pow(4, m + 1);
		}
	}
#endif
	RID normal_tex;
	RID mesh_tex;
	RID oidn_normal_tex;
	RID position_tex;
	RID unocclude_tex;
	RID invalid_samples_tex;
	RID adaptive_stats_tex;
	RID light_source_tex;
	RID light_accum_tex;
	RID light_accum_tex2;
	RID direct_light_tex;
	RID light_environment_tex;
	RID env_cdf_buffer;
	uint32_t env_cdf_width = 0;
	uint32_t env_cdf_height = 0;
	double env_irradiance = 0.0; // Irradiance an upward surface would get from the whole sky.
	RID area_light_atlas_tex;
	RID shadowmask_tex;
	RID shadowmask_tex2;

	{ // create all textures
		RD::TextureFormat tf;
		tf.width = atlas_size.width;
		tf.height = atlas_size.height;
		tf.array_layers = 1;
		tf.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
		tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;

		//this will be rastered to
		tf.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_STORAGE_BIT;
		normal_tex = rd->texture_create(tf, RD::TextureView());
		tf.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;
		position_tex = rd->texture_create(tf, RD::TextureView());
		unocclude_tex = rd->texture_create(tf, RD::TextureView());
		tf.format = RD::DATA_FORMAT_R32_UINT;
		tf.array_layers = atlas_slices;
		mesh_tex = rd->texture_create(tf, RD::TextureView());
		invalid_samples_tex = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(invalid_samples_tex, Color(0, 0, 0, 0), 0, 1, 0, atlas_slices);

		// Per-texel luminance statistics for adaptive sampling, staged per slice like light_accum_tex.
		RD::TextureFormat stats_format = tf;
		stats_format.format = RD::DATA_FORMAT_R32G32_SFLOAT;
		stats_format.array_layers = 1;
		stats_format.usage_bits = RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT;
		adaptive_stats_tex = rd->texture_create(stats_format, RD::TextureView());

		tf.usage_bits = RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_STORAGE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT | RD::TEXTURE_USAGE_CAN_COPY_TO_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;

		// Global outputs and ray-hit inputs use every atlas slice.
		tf.array_layers = atlas_slices;

		// shadowmask
		if (p_bake_shadowmask) {
			tf.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;

			shadowmask_tex = rd->texture_create(tf, RD::TextureView());
			rd->texture_clear(shadowmask_tex, Color(0, 0, 0, 0), 0, 1, 0, atlas_slices);

			shadowmask_tex2 = rd->texture_create(tf, RD::TextureView());
			rd->texture_clear(shadowmask_tex2, Color(0, 0, 0, 0), 0, 1, 0, atlas_slices);
		}

		// lightmap
		// Direct light is generated one slice at a time in a storage-compatible
		// format, then packed into the global read-only lookup texture.
		tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		tf.array_layers = 1;

		light_source_tex = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(light_source_tex, Color(0, 0, 0, 0), 0, 1, 0, 1);

		// Accumulation only writes the current atlas slice. Keep one reusable set
		// of coefficients while tracing and stage completed slices for later.
		tf.format = RD::DATA_FORMAT_R16G16B16A16_SFLOAT;
		tf.array_layers = p_bake_sh ? 4 : 1;
		light_accum_tex = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(light_accum_tex, Color(0, 0, 0, 0), 0, 1, 0, tf.array_layers);
		direct_light_tex = rd->texture_create(tf, RD::TextureView());
		rd->texture_clear(direct_light_tex, Color(0, 0, 0, 0), 0, 1, 0, tf.array_layers);
		// Direct and indirect passes require this binding, but do not write it.
		// Keep a one-layer placeholder until post-processing needs real scratch.
		RD::TextureFormat placeholder_format = tf;
		placeholder_format.array_layers = 1;
		light_accum_tex2 = rd->texture_create(placeholder_format, RD::TextureView());

		//env
		{
			Ref<Image> panorama_tex;
			if (p_environment_panorama.is_valid()) {
				panorama_tex = p_environment_panorama;
				panorama_tex->convert(Image::FORMAT_RGBAF);
			} else {
				panorama_tex.instantiate();
				panorama_tex->initialize_data(8, 8, false, Image::FORMAT_RGBAF);
				panorama_tex->fill(Color(0, 0, 0, 1));
			}

			RD::TextureFormat tfp;
			tfp.width = panorama_tex->get_width();
			tfp.height = panorama_tex->get_height();
			tfp.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
			tfp.format = RD::DATA_FORMAT_R32G32B32A32_SFLOAT;

			Vector<Vector<uint8_t>> tdata;
			tdata.push_back(panorama_tex->get_data());
			light_environment_tex = rd->texture_create(tfp, RD::TextureView(), tdata);

#ifdef DEBUG_TEXTURES
			panorama_tex->save_exr("res://0_panorama.exr", false);
#endif

			// Importance sampling tables for the environment, see sample_environment() in lm_compute.glsl.
			// Layout: per-cell pdf (w * h), marginal row CDF (h), per-row conditional CDFs (w * h).
			const int src_w = panorama_tex->get_width();
			const int src_h = panorama_tex->get_height();
			const int cdf_w = MIN(src_w, 256);
			const int cdf_h = MIN(src_h, 128);
			Vector<float> env_cdf;
			env_cdf.resize(cdf_w * cdf_h * 2 + cdf_h);
			env_cdf.fill(0.0f);
			float *cell_pdf = env_cdf.ptrw();
			float *marginal = cell_pdf + cdf_w * cdf_h;
			float *conditional = marginal + cdf_h;

			const float *src = reinterpret_cast<const float *>(tdata[0].ptr());
			for (int y = 0; y < src_h; y++) {
				const int cy = y * cdf_h / src_h;
				for (int x = 0; x < src_w; x++) {
					const float *px = src + (y * src_w + x) * 4;
					const float luminance = px[0] * 0.2126f + px[1] * 0.7152f + px[2] * 0.0722f;
					if (Math::is_finite(luminance) && luminance > 0.0f) {
						cell_pdf[cy * cdf_w + x * cdf_w / src_w] += luminance;
					}
				}
			}

			double total = 0.0;
			for (int cy = 0; cy < cdf_h; cy++) {
				// Rows near the poles cover less solid angle.
				const float sin_theta = Math::sin(Math::PI * (cy + 0.5f) / cdf_h);
				double row_sum = 0.0;
				for (int cx = 0; cx < cdf_w; cx++) {
					cell_pdf[cy * cdf_w + cx] *= sin_theta;
					row_sum += cell_pdf[cy * cdf_w + cx];
					conditional[cy * cdf_w + cx] = row_sum;
				}
				for (int cx = 0; cx < cdf_w; cx++) {
					conditional[cy * cdf_w + cx] = row_sum > 0.0 ? conditional[cy * cdf_w + cx] / row_sum : float(cx + 1) / cdf_w;
				}
				conditional[cy * cdf_w + cdf_w - 1] = 1.0f;
				total += row_sum;
				marginal[cy] = total;
			}

			if (total > 0.0) {
				for (int cy = 0; cy < cdf_h; cy++) {
					marginal[cy] /= total;
				}
				marginal[cdf_h - 1] = 1.0f;
				for (int i = 0; i < cdf_w * cdf_h; i++) {
					cell_pdf[i] *= (cdf_w * cdf_h) / total;
				}
				env_cdf_width = cdf_w;
				env_cdf_height = cdf_h;
				// total sums luminance * sin_theta per source pixel; times the pixel solid angle it integrates radiance over the sphere.
				// A uniform sky of radiance L integrates to 4 * PI * L and gives PI * L on an upward surface, hence the 0.25.
				env_irradiance = total * (2.0 * Math::PI / src_w) * (Math::PI / src_h) * 0.25 * p_environment_exposure_multiplier;
			}
			env_cdf_buffer = rd->storage_buffer_create(env_cdf.size() * sizeof(float), env_cdf.span().reinterpret<uint8_t>());
		}

		// area lights
		{
			RD::TextureFormat tformat;
			tformat.width = area_light_atlas.size.width;
			tformat.height = area_light_atlas.size.height;
			tformat.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_COLOR_ATTACHMENT_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
			tformat.format = RD::DATA_FORMAT_R8G8B8A8_UNORM;
			tformat.mipmaps = area_light_atlas.mipmap_count;

			// now fill mipmap with data from Vector<Ref<Image>> area_light_atlas.images
			Vector<Vector<uint8_t>> tdata;
			tdata.push_back(area_light_atlas.atlas_data);
			area_light_atlas_tex = rd->texture_create(tformat, RD::TextureView(), tdata);
		}
	}

	/* STEP 2: create the acceleration structure for the GPU*/

	Vector<int> slice_triangle_count;
	RID bake_parameters_buffer;
	RID vertex_buffer;
	RID triangle_buffer;
	RID lights_buffer;
	RID triangle_indices_buffer;
	RID cluster_indices_buffer;
	RID cluster_aabbs_buffer;
	RID grid_texture;
	RID seams_buffer;
	RID probe_positions_buffer;
	RaytracingResources raytracing;

	Vector<int> slice_seam_count;
	Vector<Vector<int>> slice_seam_sources;

	const uint32_t cluster_size = 16;
	err = _create_acceleration_structures(rd, atlas_size, atlas_slices, bounds, grid_size, cluster_size, probe_positions, slice_triangle_count, slice_seam_count, slice_seam_sources, vertex_buffer, triangle_buffer, lights_buffer, triangle_indices_buffer, cluster_indices_buffer, cluster_aabbs_buffer, probe_positions_buffer, grid_texture, seams_buffer, raytracing, p_step_function, p_bake_userdata);
	if (err != OK) {
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	RID emissive_cdf_buffer;
	{
		// Even when nothing emits, the buffer must exist.
		static const uint32_t empty_table[2] = {};
		Span<uint8_t> eb = (emissive_table.is_empty() ? Span(empty_table) : emissive_table.span()).reinterpret<uint8_t>();
		emissive_cdf_buffer = rd->storage_buffer_create(eb.size(), eb);
		if (emissive_cdf_buffer.is_null()) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
	}

	const int max_region_size = Math::nearest_power_of_2_templated(int(GLOBAL_GET("rendering/lightmapping/bake_performance/region_size")));
	const int x_regions = Math::division_round_up(atlas_size.width, max_region_size);
	const int y_regions = Math::division_round_up(atlas_size.height, max_region_size);

	// Conservative UV bounds include wireframe coverage and partial 8x8 groups. Build
	// once, before dropping CPU geometry; no GPU readback is needed to skip tiles.
	Vector<uint8_t> rt_active_regions;
	Vector<int> rt_active_region_counts;
	// The mask only depends on UV coverage, so the software tracer and the direct pass use it too.
	{
		rt_active_regions.resize(atlas_slices * x_regions * y_regions);
		rt_active_regions.fill(0);
		for (const MeshInstance &mesh : mesh_instances) {
			const Vector2 uv_scale = Vector2(mesh.data.lightmap_size) / Vector2(atlas_size);
			const Vector2 uv_offset = Vector2(mesh.offset) / Vector2(atlas_size);
			for (int vertex = 0; vertex < mesh.data.uv2.size(); vertex += 3) {
				Vector2 min_uv = (mesh.data.uv2[vertex] * uv_scale + uv_offset) * Vector2(atlas_size);
				Vector2 max_uv = min_uv;
				bool finite = true;
				for (int corner = 0; corner < 3; corner++) {
					const Vector2 uv = (mesh.data.uv2[vertex + corner] * uv_scale + uv_offset) * Vector2(atlas_size);
					finite &= uv.is_finite();
					min_uv = min_uv.min(uv);
					max_uv = max_uv.max(uv);
				}
				const int min_x = finite ? int(CLAMP(Math::floor((min_uv.x - 8.0) / max_region_size), 0.0, double(x_regions - 1))) : 0;
				const int max_x = finite ? int(CLAMP(Math::floor((max_uv.x + 8.0) / max_region_size), 0.0, double(x_regions - 1))) : x_regions - 1;
				const int min_y = finite ? int(CLAMP(Math::floor((min_uv.y - 8.0) / max_region_size), 0.0, double(y_regions - 1))) : 0;
				const int max_y = finite ? int(CLAMP(Math::floor((max_uv.y + 8.0) / max_region_size), 0.0, double(y_regions - 1))) : y_regions - 1;
				for (int x = min_x; x <= max_x; x++) {
					for (int y = min_y; y <= max_y; y++) {
						rt_active_regions.write[(mesh.slice * x_regions + x) * y_regions + y] = 1;
					}
				}
			}
		}
		rt_active_region_counts.resize(atlas_slices);
		rt_active_region_counts.fill(0);
		for (int slice = 0; slice < atlas_slices; slice++) {
			for (int region = 0; region < x_regions * y_regions; region++) {
				rt_active_region_counts.write[slice] += rt_active_regions[slice * x_regions * y_regions + region];
			}
		}
	}

	for (MeshInstance &mesh : mesh_instances) {
		mesh.data.points.clear();
		mesh.data.rt_points.clear();
		mesh.data.normal.clear();
		mesh.data.uv2.clear();
		mesh.data.material.clear();
	}

	// The index of the directional light used for shadowmasking.
	int shadowmask_light_idx = -1;

	// Find the directional light index in the sorted lights array.
	if (p_bake_shadowmask) {
		int shadowmask_lights_count = 0;

		for (int i = 0; i < lights.size(); i++) {
			if (lights[i].type == LightType::LIGHT_TYPE_DIRECTIONAL && !lights[i].static_bake) {
				if (shadowmask_light_idx < 0) {
					shadowmask_light_idx = i;
				}
				shadowmask_lights_count += 1;
			}
		}

		if (shadowmask_lights_count > 1) {
			WARN_PRINT(
					vformat("%d directional lights detected for shadowmask baking. Only %s will be used.",
							shadowmask_lights_count, light_metadata[shadowmask_light_idx].name));
		}
	}

	// Create global bake parameters buffer.
	BakeParameters bake_parameters;
	bake_parameters.world_size[0] = bounds.size.x;
	bake_parameters.world_size[1] = bounds.size.y;
	bake_parameters.world_size[2] = bounds.size.z;
	bake_parameters.bias = p_bias;
	bake_parameters.to_cell_offset[0] = bounds.position.x;
	bake_parameters.to_cell_offset[1] = bounds.position.y;
	bake_parameters.to_cell_offset[2] = bounds.position.z;
	bake_parameters.grid_size = grid_size;
	bake_parameters.to_cell_size[0] = (1.0 / bounds.size.x) * float(grid_size);
	bake_parameters.to_cell_size[1] = (1.0 / bounds.size.y) * float(grid_size);
	bake_parameters.to_cell_size[2] = (1.0 / bounds.size.z) * float(grid_size);
	bake_parameters.light_count = lights.size();
	bake_parameters.env_transform[0] = p_environment_transform.rows[0][0];
	bake_parameters.env_transform[1] = p_environment_transform.rows[1][0];
	bake_parameters.env_transform[2] = p_environment_transform.rows[2][0];
	bake_parameters.env_transform[3] = 0.0f;
	bake_parameters.env_transform[4] = p_environment_transform.rows[0][1];
	bake_parameters.env_transform[5] = p_environment_transform.rows[1][1];
	bake_parameters.env_transform[6] = p_environment_transform.rows[2][1];
	bake_parameters.env_transform[7] = 0.0f;
	bake_parameters.env_transform[8] = p_environment_transform.rows[0][2];
	bake_parameters.env_transform[9] = p_environment_transform.rows[1][2];
	bake_parameters.env_transform[10] = p_environment_transform.rows[2][2];
	bake_parameters.env_transform[11] = 0.0f;
	bake_parameters.atlas_size[0] = atlas_size.width;
	bake_parameters.atlas_size[1] = atlas_size.height;
	bake_parameters.exposure_normalization = p_exposure_normalization;
	bake_parameters.bounces = p_bounces;
	bake_parameters.bounce_indirect_energy = p_bounce_indirect_energy;
	bake_parameters.shadowmask_light_idx = shadowmask_light_idx;
	// Same number of rays for transparency regardless of quality (it's more of a retry rather than shooting new ones).
	bake_parameters.transparency_rays = GLOBAL_GET("rendering/lightmapping/bake_performance/max_transparency_rays");
	bake_parameters.supersampling_factor = p_supersampling_factor;
	bake_parameters.ao_distance = p_ao_distance;
	bake_parameters.ao_strength = p_ao_strength;
	bake_parameters.ao_power = p_ao_power;
	bake_parameters.ao_contact_distance = p_ao_contact_distance;
	bake_parameters.ao_contact_strength = p_ao_contact_strength;
	bake_parameters.environment_exposure_multiplier = p_environment_exposure_multiplier;
	bake_parameters.indirect_sample_clamp = p_indirect_sample_clamp;
	bake_parameters.env_cdf_width = env_cdf_width;
	bake_parameters.env_cdf_height = env_cdf_height;
	bake_parameters.emissive_count = emissive_table.size() / 2;
	if (bake_parameters.emissive_count > 0) {
		if (env_cdf_width == 0) {
			bake_parameters.emissive_probability = 1.0f;
		} else {
			// Irradiance from all emitters at a typical distance (a quarter of the scene diagonal), compared to the sky's.
			// shortcut: ignores occlusion, so indoor scenes undersell emissives; MIS keeps it unbiased, only noise shifts.
			const double distance = MAX(bounds.size.length() * 0.25, 0.01);
			const double emissive_irradiance = emissive_total_power / (distance * distance);
			const double total_irradiance = emissive_irradiance + env_irradiance;
			const double probability = total_irradiance > 0.0 ? emissive_irradiance / total_irradiance : 0.5;
			// The estimate is rough (no occlusion), so neither source goes below a quarter of the samples:
			// that costs at most 2x variance on the other one, instead of starving indoor lamps next to a bright sky.
			bake_parameters.emissive_probability = CLAMP(float(probability), 0.25f, 0.75f);
		}
	}
	emissive_table.clear(); // Already uploaded to emissive_cdf_buffer.
	bake_parameters.adaptive_threshold = GLOBAL_GET("rendering/lightmapping/bake_quality/adaptive_sampling_threshold");

	bake_parameters_buffer = rd->uniform_buffer_create(sizeof(BakeParameters));
	rd->buffer_update(bake_parameters_buffer, 0, sizeof(BakeParameters), &bake_parameters);

	if (p_step_function) {
		if (p_step_function(0.47, RTR("Preparing shaders"), p_bake_userdata, true)) {
			return BAKE_ERROR_USER_ABORTED;
		}
	}

	//shaders
	Ref<RDShaderFile> raster_shader;
	raster_shader.instantiate();
	err = raster_shader->parse_versions_from_text(lm_raster_shader_glsl);
	if (err != OK) {
		raster_shader->print_errors("raster_shader");
	}
	ERR_FAIL_COND_V(err != OK, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	RID rasterize_shader = rd->shader_create_from_spirv(raster_shader->get_spirv_stages());

	ERR_FAIL_COND_V(rasterize_shader.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES); //this is a bug check, though, should not happen

	RID sampler;
	{
		RD::SamplerState s;
		s.mag_filter = RD::SAMPLER_FILTER_LINEAR;
		s.min_filter = RD::SAMPLER_FILTER_LINEAR;
		s.max_lod = 0;

		sampler = rd->sampler_create(s);
	}

	RID area_light_atlas_sampler;
	{
		RD::SamplerState s;
		s.mag_filter = RD::SAMPLER_FILTER_LINEAR;
		s.min_filter = RD::SAMPLER_FILTER_LINEAR;
		s.repeat_u = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;
		s.repeat_v = RD::SAMPLER_REPEAT_MODE_CLAMP_TO_EDGE;

		area_light_atlas_sampler = rd->sampler_create(s);
	}

	Vector<RD::Uniform> base_uniforms;
	{
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_UNIFORM_BUFFER;
			u.binding = 0;
			u.append_id(bake_parameters_buffer);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 1;
			u.append_id(vertex_buffer);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 2;
			u.append_id(triangle_buffer);
			base_uniforms.push_back(u);
		}
		if (!raytracing.tlas.is_valid()) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 3;
			u.append_id(triangle_indices_buffer);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 4;
			u.append_id(lights_buffer);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 5;
			u.append_id(seams_buffer);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 6;
			u.append_id(probe_positions_buffer);
			base_uniforms.push_back(u);
		}
		if (!raytracing.tlas.is_valid()) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.binding = 7;
			u.append_id(grid_texture);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.binding = 8;
			u.append_id(albedo_array_tex);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
			u.binding = 9;
			u.append_id(emission_array_tex);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
			u.binding = 10;
			u.append_id(sampler);
			base_uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_SAMPLER;
			u.binding = 11;
			u.append_id(area_light_atlas_sampler);
			base_uniforms.push_back(u);
		}
		if (!raytracing.tlas.is_valid()) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 12;
			u.append_id(cluster_indices_buffer);
			base_uniforms.push_back(u);
		}
		if (!raytracing.tlas.is_valid()) {
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
			u.binding = 13;
			u.append_id(cluster_aabbs_buffer);
			base_uniforms.push_back(u);
		}
	}

	if (raytracing.tlas.is_valid()) {
		RD::Uniform uniform;
		uniform.uniform_type = RD::UNIFORM_TYPE_ACCELERATION_STRUCTURE;
		uniform.binding = 16;
		uniform.append_id(raytracing.tlas);
		base_uniforms.push_back(uniform);
		RD::Uniform triangle_map;
		triangle_map.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
		triangle_map.binding = 17;
		triangle_map.append_id(raytracing.triangle_map_buffer);
		base_uniforms.push_back(triangle_map);
	}

	RID raster_base_uniform = rd->uniform_set_create(base_uniforms, rasterize_shader, 0);
	RID raster_depth_buffer;
	{
		RD::TextureFormat tf;
		tf.width = atlas_size.width;
		tf.height = atlas_size.height;
		tf.depth = 1;
		tf.texture_type = RD::TEXTURE_TYPE_2D;
		tf.usage_bits = RD::TEXTURE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
		tf.format = RD::DATA_FORMAT_D32_SFLOAT;
		tf.is_discardable = true;

		raster_depth_buffer = rd->texture_create(tf, RD::TextureView());
	}

	rd->submit();
	rd->sync();

	/* STEP 3: Geometry is rasterized into reusable one-layer textures as each
	 * atlas slice is processed. */

	/* Plot direct light */

	Ref<RDShaderFile> compute_shader;
	String defines;
	defines += "\n#define CLUSTER_SIZE " + uitos(cluster_size) + "\n";

	// Be conservative: filtered cutout masks are binary only when every triangle uses
	// alpha scissor. Otherwise require the entire atlas to be opaque, including padding,
	// so filtering cannot introduce partial transmission at UV island or mesh boundaries.
	bool binary_shadows = true;
	for (const MeshInstance &mi : mesh_instances) {
		if (mi.data.alpha_scissor_threshold.is_empty()) {
			binary_shadows = false;
			break;
		}
		for (float threshold : mi.data.alpha_scissor_threshold) {
			if (threshold < 0.0f) {
				binary_shadows = false;
				break;
			}
		}
		if (!binary_shadows) {
			break;
		}
	}
	for (MeshInstance &mesh : mesh_instances) {
		mesh.data.alpha_scissor_threshold.clear();
	}
	if (binary_shadows) {
		defines += "\n#define USE_BINARY_SHADOWS\n";
	}

	if (p_bake_sh) {
		defines += "\n#define USE_SH_LIGHTMAPS\n";
	}

	if (p_texture_for_bounces) {
		defines += "\n#define USE_LIGHT_TEXTURE_FOR_BOUNCES\n";
	}

	if (p_bake_shadowmask) {
		defines += "\n#define USE_SHADOWMASK\n";
	}

	// Try hardware first. Material/UV data remains available in the shared GPU
	// buffers; only an RT setup failure downloads it to build the software grid.
	const char *compute_versions[] = { "unocclude", "primary", "secondary", "light_probes", "ambient_occlusion" };
	RID compute_shaders[5] = {};
	RID compute_pipelines[5] = {};
	RID compute_base_uniform_set;
	const int compute_count = p_bake_ao ? 5 : 4;
	bool hardware_raytracing = raytracing.tlas.is_valid();
	for (;;) {
		compute_shader.instantiate();
		String tracing_defines = defines;
		if (hardware_raytracing) {
			tracing_defines += "\n#define USE_HARDWARE_RAYTRACING\n";
		} else {
			tracing_defines += "\n#define USE_SOFTWARE_TRACING\n";
		}
		// Ray-query builtins require GLSL 4.60. Leave the software variant at
		// 4.50 so its existing driver requirements remain unchanged.
		String compute_source = lm_compute_shader_glsl;
		if (hardware_raytracing) {
			compute_source = compute_source.replace("#version 450", "#version 460");
		}
		err = compute_shader->parse_versions_from_text(compute_source, tracing_defines);
		if (err == OK) {
			for (int i = 0; i < compute_count; i++) {
				compute_shaders[i] = rd->shader_create_from_spirv(compute_shader->get_spirv_stages(compute_versions[i]));
				if (compute_shaders[i].is_null()) {
					err = ERR_CANT_CREATE;
					break;
				}
				compute_pipelines[i] = rd->compute_pipeline_create(compute_shaders[i]);
				if (compute_pipelines[i].is_null()) {
					err = ERR_CANT_CREATE;
					break;
				}
			}
		}
		if (err == OK) {
			compute_base_uniform_set = rd->uniform_set_create(base_uniforms, compute_shaders[1], 0);
			if (compute_base_uniform_set.is_null()) {
				err = ERR_CANT_CREATE;
			}
		}
		if (err == OK) {
			break;
		}
		for (int i = 0; i < compute_count; i++) {
			if (compute_pipelines[i].is_valid()) {
				rd->free_rid(compute_pipelines[i]);
				compute_pipelines[i] = RID();
			}
			if (compute_shaders[i].is_valid()) {
				rd->free_rid(compute_shaders[i]);
				compute_shaders[i] = RID();
			}
		}
		if (!hardware_raytracing) {
			compute_shader->print_errors("compute_shader");
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		WARN_PRINT("Lightmapper: hardware RT shaders, pipelines or bindings are unavailable; using compute tracing.");
		hardware_raytracing = false;
		for (int i = base_uniforms.size() - 1; i >= 0; i--) {
			if (base_uniforms[i].binding == 16 || base_uniforms[i].binding == 17) {
				base_uniforms.remove_at(i);
			}
		}
		// Uniform sets depend on every supplied resource, including unused RT
		// bindings. Free this set before the TLAS/map invalidate it recursively.
		if (rd->uniform_set_is_valid(raster_base_uniform)) {
			rd->free_rid(raster_base_uniform);
		}
		raster_base_uniform = RID();
		raytracing.clear(rd);
		// RT inputs are already uploaded. A rare shader/pipeline failure can
		// recover geometry from these buffers without repeating material baking,
		// atlas packing, scene gathering or probe generation.
		Vector<uint8_t> fallback_vertices = rd->buffer_get_data(vertex_buffer);
		Vector<uint8_t> fallback_triangles = rd->buffer_get_data(triangle_buffer);
		if (fallback_vertices.is_empty() || fallback_triangles.is_empty() || fallback_vertices.size() % sizeof(Vertex) != 0 || fallback_triangles.size() % sizeof(Triangle) != 0) {
			err = ERR_CANT_CREATE;
		} else {
			err = _create_software_acceleration_structure(rd, fallback_vertices.span().reinterpret<Vertex>(), fallback_triangles.span().reinterpret<Triangle>(), bounds, grid_size, cluster_size, triangle_indices_buffer, cluster_indices_buffer, cluster_aabbs_buffer, grid_texture);
		}
		const int software_bindings[4] = { 3, 7, 12, 13 };
		const RID software_resources[4] = { triangle_indices_buffer, grid_texture, cluster_indices_buffer, cluster_aabbs_buffer };
		for (int index = 0; index < 4; index++) {
			RD::Uniform uniform;
			uniform.binding = software_bindings[index];
			uniform.uniform_type = index == 1 ? RD::UNIFORM_TYPE_TEXTURE : RD::UNIFORM_TYPE_STORAGE_BUFFER;
			uniform.append_id(software_resources[index]);
			base_uniforms.push_back(uniform);
		}
		if (err == OK) {
			raster_base_uniform = rd->uniform_set_create(base_uniforms, rasterize_shader, 0);
			if (raster_base_uniform.is_null()) {
				err = ERR_CANT_CREATE;
			}
		}
		if (err != OK) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
	}
	print_verbose(hardware_raytracing ? "Lightmapper: using hardware ray queries." : "Lightmapper: using software compute ray tracing.");
	const int passes_per_submit = hardware_raytracing ? CLAMP(int(GLOBAL_GET("rendering/lightmapping/bake_performance/max_passes_per_submit")), 1, 8) : 1;

	RID compute_shader_unocclude = compute_shaders[0];
	RID compute_shader_unocclude_pipeline = compute_pipelines[0];
	RID compute_shader_primary = compute_shaders[1];
	RID compute_shader_primary_pipeline = compute_pipelines[1];
	RID compute_shader_secondary = compute_shaders[2];
	RID compute_shader_secondary_pipeline = compute_pipelines[2];
	RID compute_shader_light_probes = compute_shaders[3];
	RID compute_shader_light_probes_pipeline = compute_pipelines[3];
	RID compute_shader_ao = compute_shaders[4];
	RID compute_shader_ao_pipeline = compute_pipelines[4];

	auto create_dummy_material_texture = [&](RD::DataFormat p_format) -> RID {
		RD::TextureFormat format;
		format.width = 1;
		format.height = 1;
		format.array_layers = 1;
		format.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
		format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT;
		format.format = p_format;
		return rd->texture_create(format, RD::TextureView());
	};
	auto set_base_texture = [&](uint32_t p_binding, RID p_texture) {
		for (RD::Uniform &uniform : base_uniforms) {
			if (uniform.binding == p_binding) {
				uniform.set_id(0, p_texture);
				return;
			}
		}
	};
	auto free_base_uniform_sets = [&]() {
		if (compute_base_uniform_set.is_valid()) {
			rd->free_rid(compute_base_uniform_set);
			compute_base_uniform_set = RID();
		}
		if (raster_base_uniform.is_valid()) {
			rd->free_rid(raster_base_uniform);
			raster_base_uniform = RID();
		}
	};
	auto recreate_base_uniform_sets = [&]() -> bool {
		free_base_uniform_sets();
		raster_base_uniform = rd->uniform_set_create(base_uniforms, rasterize_shader, 0);
		compute_base_uniform_set = rd->uniform_set_create(base_uniforms, compute_shader_primary, 0);
		return raster_base_uniform.is_valid() && compute_base_uniform_set.is_valid();
	};

	const Vector3i geometry_group_size(Math::division_round_up(atlas_size.x, 8), Math::division_round_up(atlas_size.y, 8), 1);
	// Remaining uploads and geometry preparation are ordered by the resource
	// graph with the first lighting dispatch; no empty setup round-trip here.

	if (p_step_function) {
		if (p_step_function(0.49, RTR("Un-occluding geometry"), p_bake_userdata, true)) {
			return BAKE_ERROR_USER_ABORTED;
		}
	}

	PushConstant push_constant = {};
	push_constant.denoiser_range = p_use_denoiser ? p_denoiser_range : 1.0;

	/* Raster and unocclude one atlas slice into the reusable geometry textures. */
	auto prepare_geometry_slice = [&](int p_slice) {
		_raster_geometry_slice(rd, atlas_size, p_slice, grid_size, bounds, p_bias, slice_triangle_count, position_tex, unocclude_tex, normal_tex, mesh_tex, raster_depth_buffer, rasterize_shader, raster_base_uniform);
		Vector<RD::Uniform> uniforms;
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.binding = 0;
			u.append_id(position_tex);
			uniforms.push_back(u);
		}
		{
			RD::Uniform u;
			u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
			u.binding = 1;
			u.append_id(unocclude_tex);
			uniforms.push_back(u);
		}

		RID unocclude_uniform_set = rd->uniform_set_create(uniforms, compute_shader_unocclude, 1);

		RD::ComputeListID compute_list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_unocclude_pipeline);
		rd->compute_list_bind_uniform_set(compute_list, compute_base_uniform_set, 0);
		rd->compute_list_bind_uniform_set(compute_list, unocclude_uniform_set, 1);

		push_constant.atlas_slice = p_slice;
		push_constant.geometry_slice = 0;
		// Geometry preparation covers the whole atlas, not the last ray tile.
		push_constant.region_ofs[0] = 0;
		push_constant.region_ofs[1] = 0;
		rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
		rd->compute_list_dispatch(compute_list, geometry_group_size.x, geometry_group_size.y, geometry_group_size.z);
		rd->compute_list_end(); //done
		rd->free_rid(unocclude_uniform_set);
	};

	if (p_step_function) {
		if (p_step_function(0.5, RTR("Plot direct lighting"), p_bake_userdata, true)) {
			return BAKE_ERROR_USER_ABORTED;
		}
	}

	// Set ray count to the quality used for direct light and bounces.
	switch (p_quality) {
		case BAKE_QUALITY_LOW: {
			push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/low_quality_ray_count");
		} break;
		case BAKE_QUALITY_MEDIUM: {
			push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/medium_quality_ray_count");
		} break;
		case BAKE_QUALITY_HIGH: {
			push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/high_quality_ray_count");
		} break;
		case BAKE_QUALITY_ULTRA: {
			push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/ultra_quality_ray_count");
		} break;
	}

	push_constant.ray_count = CLAMP(push_constant.ray_count, 16u, 8192u);
	const uint32_t lighting_ray_count = push_constant.ray_count;
	const int light_coefficients = p_bake_sh ? 4 : 1;
	// Lightmap layers staged between passes. Kept in RAM when they fit comfortably,
	// otherwise in the editor cache directory.
	struct StagedLightLayers {
		bool in_memory = false;
		String prefix; // Files are named prefix + index.
		Vector<String> paths;
		Vector<Vector<uint8_t>> data;
		void setup(int p_count, const String &p_prefix, bool p_in_memory) {
			in_memory = p_in_memory;
			prefix = p_prefix;
			if (in_memory) {
				data.resize(p_count);
				return;
			}
			paths.resize(p_count);
			for (int i = 0; i < p_count; i++) {
				paths.write[i] = p_prefix + itos(i);
			}
		}
		int size() const { return in_memory ? data.size() : paths.size(); }
		bool store(int p_index, const Vector<uint8_t> &p_data) {
			if (in_memory) {
				data.write[p_index] = p_data;
				return true;
			}
			Ref<FileAccess> file = FileAccess::open(paths[p_index], FileAccess::WRITE);
			return file.is_valid() && file->store_buffer(p_data);
		}
		Vector<uint8_t> load(int p_index) const {
			return in_memory ? data[p_index] : FileAccess::get_file_as_bytes(paths[p_index]);
		}
		void clear() {
			for (const String &path : paths) {
				DirAccess::remove_absolute(path);
			}
			paths.clear();
			data.clear();
		}
		~StagedLightLayers() { clear(); }
	};
	StagedLightLayers staged_light, staged_source, staged_direct;
	// Probe-only bakes that trace lights directly never read the lightmap, so skip plotting it.
	const bool plot_direct_light = p_bake_lightmaps || p_texture_for_bounces;
	// The bounce pass reads direct light back: AO treats it apart, and adaptive sampling must not rescale it.
	const bool stage_direct = p_bake_lightmaps && p_bounces > 0 && (p_bake_ao || bake_parameters.adaptive_threshold > 0.0f);
	{
		const int light_layers = p_bake_lightmaps ? atlas_slices * light_coefficients : 0;
		const int source_layers = plot_direct_light ? atlas_slices : 0;
		// Without bounces, AO runs in the direct pass while direct light is still on the GPU.
		const int direct_layers = stage_direct ? atlas_slices * light_coefficients : 0;
		const int64_t layer_pixels = int64_t(atlas_size.width) * atlas_size.height;
		// RGBA half layers, plus R11G11B10 source layers.
		const int64_t staged_bytes = (light_layers + direct_layers) * layer_pixels * 8 + source_layers * layer_pixels * 4;
		const int64_t available = int64_t(OS::get_singleton()->get_memory_info().get("available", -1));
		const bool in_memory = available > 0 && staged_bytes <= available / 4;
		const String cache_prefix = EditorPaths::get_singleton()->get_cache_dir().path_join(vformat("lightmap_%d_", OS::get_singleton()->get_process_id()));
		// External OIDN reads and writes the light layers as files.
		staged_light.setup(light_layers, cache_prefix + "accum_", in_memory && !(p_use_denoiser && denoiser == 1));
		staged_source.setup(source_layers, cache_prefix + "source_", in_memory);
		staged_direct.setup(direct_layers, cache_prefix + "direct_", in_memory);
	}
	auto load_staged_light_slice = [&](int p_slice, RID p_texture) -> bool {
		for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
			if (rd->texture_update(p_texture, coefficient, staged_light.load(p_slice * light_coefficients + coefficient)) != OK) {
				return false;
			}
		}
		return true;
	};
	auto store_staged_light_slice = [&](int p_slice, RID p_texture) -> bool {
		for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
			if (!staged_light.store(p_slice * light_coefficients + coefficient, rd->texture_get_data(p_texture, coefficient))) {
				return false;
			}
		}
		return true;
	};

	/* AMBIENT OCCLUSION */
	// Applied to each slice as soon as its light is final (after the direct pass,
	// or after its bounces), reusing that pass's rasterized geometry and resident
	// light instead of re-rasterizing and round-tripping every slice again.
	RID ao_uniform_set;
	if (p_bake_ao) {
		Vector<RD::Uniform> uniforms;
		for (int binding = 0; binding < 5; binding++) {
			RD::Uniform u;
			u.uniform_type = binding == 0 || binding == 3 ? RD::UNIFORM_TYPE_IMAGE : RD::UNIFORM_TYPE_TEXTURE;
			u.binding = binding;
			u.append_id(binding == 0 ? light_accum_tex : (binding == 1 ? position_tex : (binding == 2 ? normal_tex : (binding == 3 ? direct_light_tex : unocclude_tex))));
			uniforms.push_back(u);
		}
		ao_uniform_set = rd->uniform_set_create(uniforms, compute_shader_ao, 1);
	}
	auto apply_ao_slice = [&](int p_slice) {
		PushConstant ao_push_constant = push_constant;
		ao_push_constant.ray_count = CLAMP((uint32_t)p_ao_samples, 1u, 1024u);
		ao_push_constant.region_ofs[0] = 0;
		ao_push_constant.region_ofs[1] = 0;
		ao_push_constant.geometry_slice = 0;
		ao_push_constant.output_slice = 0;
		ao_push_constant.atlas_slice = p_slice;
		RD::ComputeListID compute_list = rd->compute_list_begin();
		rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_ao_pipeline);
		rd->compute_list_bind_uniform_set(compute_list, compute_base_uniform_set, 0);
		rd->compute_list_bind_uniform_set(compute_list, ao_uniform_set, 1);
		rd->compute_list_set_push_constant(compute_list, &ao_push_constant, sizeof(PushConstant));
		rd->compute_list_dispatch(compute_list, geometry_group_size.x, geometry_group_size.y, geometry_group_size.z);
		rd->compute_list_end();
		rd->submit();
		rd->sync();
	};

	/* PRIMARY (direct) LIGHT PASS */
	if (plot_direct_light) {
		Vector<RD::Uniform> uniforms;
		{
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 0;
				u.append_id(light_source_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 1;
				u.append_id(light_accum_tex2); // Will be unused.
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 7;
				u.append_id(direct_light_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 2;
				u.append_id(position_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 3;
				u.append_id(normal_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 4;
				u.append_id(light_accum_tex);
				uniforms.push_back(u);
			}

			if (p_bake_shadowmask) {
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 5;
				u.append_id(shadowmask_tex);
				uniforms.push_back(u);
			}

			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 6;
				u.append_id(area_light_atlas_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 8;
				u.append_id(unocclude_tex);
				uniforms.push_back(u);
			}
		}

		RID light_uniform_set = rd->uniform_set_create(uniforms, compute_shader_primary, 1);

		int count = 0;
		int total = 0;
		for (int slice_regions : rt_active_region_counts) {
			total += slice_regions;
		}
		for (int s = 0; s < atlas_slices; s++) {
			int pending = 0;
			rd->texture_clear(light_source_tex, Color(0, 0, 0, 0), 0, 1, 0, 1);
			rd->texture_clear(light_accum_tex, Color(0, 0, 0, 0), 0, 1, 0, light_coefficients);
			prepare_geometry_slice(s);
			push_constant.atlas_slice = s;
			push_constant.geometry_slice = 0;
			push_constant.output_slice = 0;

			for (int i = 0; i < x_regions; i++) {
				for (int j = 0; j < y_regions; j++) {
					if (!rt_active_regions[(s * x_regions + i) * y_regions + j]) {
						continue; // No texels: the shader would return at once, but the dispatch and its sync are not free.
					}
					int x = i * max_region_size;
					int y = j * max_region_size;
					int w = MIN((i + 1) * max_region_size, atlas_size.width) - x;
					int h = MIN((j + 1) * max_region_size, atlas_size.height) - y;

					push_constant.region_ofs[0] = x;
					push_constant.region_ofs[1] = y;

					const Vector3i group_size(Math::division_round_up(w, 8), Math::division_round_up(h, 8), 1);
					RD::ComputeListID compute_list = rd->compute_list_begin();
					rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_primary_pipeline);
					rd->compute_list_bind_uniform_set(compute_list, compute_base_uniform_set, 0);
					rd->compute_list_bind_uniform_set(compute_list, light_uniform_set, 1);
					rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
					rd->compute_list_dispatch(compute_list, group_size.x, group_size.y, group_size.z);
					rd->compute_list_end();

					const bool flush_submission = ++pending == passes_per_submit;
					if (flush_submission) {
						rd->submit();
						rd->sync();
						pending = 0;
					}

					count++;
					if (p_step_function && flush_submission) {
						int percent = count * 100 / total;
						float p = float(count) / total * 0.1;
						if (p_step_function(0.5 + p, vformat(RTR("Plot direct lighting %d%%"), percent), p_bake_userdata, false)) {
							return BAKE_ERROR_USER_ABORTED;
						}
					}
				}
			}
			if (pending > 0) {
				// Drain the partial batch before AO and readback use this slice.
				rd->submit();
				rd->sync();
			}
			if (p_bake_ao && p_bounces <= 0) {
				apply_ao_slice(s);
			}
			if (p_bake_lightmaps) {
				for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
					if (!staged_light.store(s * light_coefficients + coefficient, rd->texture_get_data(light_accum_tex, coefficient))) {
						return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
					}
				}
			}
			// Stage direct lighting while the reusable slice accumulates bounces.
			if (stage_direct) {
				for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
					if (!staged_direct.store(s * light_coefficients + coefficient, rd->texture_get_data(direct_light_tex, coefficient))) {
						return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
					}
				}
			}
			// Bounces and probes sample this bilinearly: fill empty texels so chart borders don't pull in black.
			BakeError source_dilate_error = _dilate(rd, compute_shader, base_uniforms, push_constant, light_source_tex, light_accum_tex2, atlas_size, 1);
			if (unlikely(source_dilate_error != BAKE_OK)) {
				return source_dilate_error;
			}
			Ref<Image> source_image = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH, rd->texture_get_data(light_source_tex, 0));
			if (!staged_source.store(s, _pack_r11g11b10f(source_image))) {
				return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
		}
	}
	if (light_source_tex.is_valid()) {
		rd->free_rid(light_source_tex);
	}
	{
		RD::TextureFormat source_format;
		source_format.width = atlas_size.width;
		source_format.height = atlas_size.height;
		source_format.array_layers = atlas_slices;
		source_format.texture_type = RD::TEXTURE_TYPE_2D_ARRAY;
		source_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
		source_format.format = RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32;
		light_source_tex = rd->texture_create(source_format, RD::TextureView());
		if (light_source_tex.is_null()) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		// Left unfilled when the direct pass was skipped: the shaders don't sample it then.
		for (int slice = 0; slice < staged_source.size(); slice++) {
			if (rd->texture_update(light_source_tex, slice, staged_source.load(slice)) != OK) {
				return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
		}
		staged_source.clear();
	}

#ifdef DEBUG_TEXTURES

	if (p_bake_sh) {
		for (int i = 0; i < atlas_slices * 4; i++) {
			Vector<uint8_t> s = staged_light.load(i);
			Ref<Image> img = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH, s);
			img->save_exr("res://2_light_primary_accum_" + itos(i) + ".exr", false);
		}
	}
#endif

	/* SECONDARY (indirect) LIGHT PASS(ES) */

	if (p_bake_lightmaps && p_bounces > 0) {
		Vector<RD::Uniform> uniforms;
		{
			{
				// Unused.
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 0;
				u.append_id(light_accum_tex2);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 1;
				u.append_id(light_source_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 2;
				u.append_id(position_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 3;
				u.append_id(normal_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 4;
				u.append_id(light_accum_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 5;
				u.append_id(light_environment_tex);
				uniforms.push_back(u);
			}

			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 6;
				u.append_id(area_light_atlas_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 7;
				u.append_id(invalid_samples_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 8;
				u.append_id(unocclude_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.binding = 9;
				u.append_id(env_cdf_buffer);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 10;
				u.append_id(adaptive_stats_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.binding = 11;
				u.append_id(emissive_cdf_buffer);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_IMAGE;
				u.binding = 12;
				u.append_id(direct_light_tex);
				uniforms.push_back(u);
			}
		}

		RID secondary_uniform_set;
		secondary_uniform_set = rd->uniform_set_create(uniforms, compute_shader_secondary, 1);

		const int max_rays = CLAMP(int(GLOBAL_GET("rendering/lightmapping/bake_performance/max_rays_per_pass")), 1, 8192);
		const int passes_per_dispatch = hardware_raytracing ? CLAMP(int(GLOBAL_GET("rendering/lightmapping/bake_performance/max_ray_passes_per_dispatch")), 1, 8) : 1;
		const int rays_per_dispatch = max_rays * passes_per_dispatch;
		const int ray_iterations = Math::division_round_up(int32_t(push_constant.ray_count), rays_per_dispatch);
		push_constant.ray_pass_size = max_rays;
		int active_regions = 0;
		for (int slice_regions : rt_active_region_counts) {
			active_regions += slice_regions;
		}

		if (p_step_function) {
			if (p_step_function(0.6, RTR("Integrate indirect lighting"), p_bake_userdata, true)) {
				return BAKE_ERROR_USER_ABORTED;
			}
		}

		RenderingDevice *diagnostic_main_device = RenderingDevice::get_singleton();
		auto renderer_tracked_memory = [&]() -> uint64_t {
			return diagnostic_main_device != nullptr && diagnostic_main_device != rd ? diagnostic_main_device->get_memory_usage(RenderingDevice::MEMORY_TOTAL) : 0;
		};
		print_verbose(vformat("Lightmapper indirect start: backend=%s, device=%s, atlas=%dx%d x %d, rays=%d, bounces=%d, passes_per_submit=%d, rays_per_dispatch=%d, active_regions=%d/%d, bake_tracked=%s, renderer_tracked=%s, gpu_budget=%s.",
				hardware_raytracing ? "hardware_rt" : "software_compute", rd->get_device_name(), atlas_size.width, atlas_size.height, atlas_slices, push_constant.ray_count, p_bounces, passes_per_submit, MIN(rays_per_dispatch, int(push_constant.ray_count)), active_regions, atlas_slices * x_regions * y_regions,
				String::humanize_size(rd->get_memory_usage(RenderingDevice::MEMORY_TOTAL)), String::humanize_size(renderer_tracked_memory()), String::humanize_size(rd->get_memory_budget())));
		const uint64_t indirect_start_time = OS::get_singleton()->get_ticks_usec();
		uint64_t indirect_dispatch_wait_usec = 0;
		uint64_t indirect_progress_usec = 0;
		int count = 0;
		int submissions = 0;
		// Dispatches per submission. Starts at the project setting, then follows the measured time so a submission
		// takes roughly 0.1 to 0.4 seconds: fewer waits on fast GPUs, while cancelling stays responsive on slow ones.
		int batch_size = passes_per_submit;
		int pending = 0;
		uint64_t batch_start_time = 0;
		// Returns true if the user cancelled.
		auto flush_indirect = [&]() -> bool {
			rd->submit();
			rd->sync();
			submissions++;
			// Wall time includes command recording, submission and queue waits;
			// it is deliberately not reported as a GPU timestamp measurement.
			const uint64_t batch_usec = OS::get_singleton()->get_ticks_usec() - batch_start_time;
			indirect_dispatch_wait_usec += batch_usec;
			if (pending == batch_size) { // Partial batches at the end of a slice say nothing about the size.
				if (batch_usec < 100000 && batch_size < 64) {
					batch_size *= 2;
				} else if (batch_usec > 400000 && batch_size > 1) {
					batch_size /= 2;
				}
			}
			pending = 0;
			if (!p_step_function) {
				return false;
			}
			const int total = active_regions * ray_iterations;
			const uint64_t progress_start_time = OS::get_singleton()->get_ticks_usec();
			const bool cancelled = p_step_function(0.6 + float(count) / total * 0.1, vformat(RTR("Integrate indirect lighting %d%%"), count * 100 / total), p_bake_userdata, false);
			indirect_progress_usec += OS::get_singleton()->get_ticks_usec() - progress_start_time;
			return cancelled;
		};
		for (int s = 0; s < atlas_slices; s++) {
			for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
				if (rd->texture_update(light_accum_tex, coefficient, staged_light.load(s * light_coefficients + coefficient)) != OK) {
					return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
				}
			}
			if (stage_direct) {
				for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
					if (rd->texture_update(direct_light_tex, coefficient, staged_direct.load(s * light_coefficients + coefficient)) != OK) {
						return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
					}
				}
			}
			prepare_geometry_slice(s);
			rd->texture_clear(invalid_samples_tex, Color(0, 0, 0, 0), 0, 1, s, 1);
			rd->texture_clear(adaptive_stats_tex, Color(0, 0, 0, 0), 0, 1, 0, 1);
			push_constant.atlas_slice = s;
			push_constant.geometry_slice = 0;
			push_constant.output_slice = 0;

			for (int i = 0; i < x_regions; i++) {
				for (int j = 0; j < y_regions; j++) {
					if (!rt_active_regions[(s * x_regions + i) * y_regions + j]) {
						continue;
					}
					int x = i * max_region_size;
					int y = j * max_region_size;
					int w = MIN((i + 1) * max_region_size, atlas_size.width) - x;
					int h = MIN((j + 1) * max_region_size, atlas_size.height) - y;

					push_constant.region_ofs[0] = x;
					push_constant.region_ofs[1] = y;

					const Vector3i group_size(Math::division_round_up(w, 8), Math::division_round_up(h, 8), 1);

					for (int k = 0; k < ray_iterations; k++) {
						if (pending == 0) {
							batch_start_time = OS::get_singleton()->get_ticks_usec();
						}
						RD::ComputeListID compute_list = rd->compute_list_begin();
						rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_secondary_pipeline);
						rd->compute_list_bind_uniform_set(compute_list, compute_base_uniform_set, 0);
						rd->compute_list_bind_uniform_set(compute_list, secondary_uniform_set, 1);

						push_constant.ray_from = k * rays_per_dispatch;
						push_constant.ray_to = MIN((k + 1) * rays_per_dispatch, int32_t(push_constant.ray_count));
						rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
						rd->compute_list_dispatch(compute_list, group_size.x, group_size.y, group_size.z);

						rd->compute_list_end();
						count++;
						if (++pending == batch_size && flush_indirect()) {
							return BAKE_ERROR_USER_ABORTED;
						}
					}
				}
			}
			// Drain the partial batch before AO and readback use this slice.
			if (pending > 0 && flush_indirect()) {
				return BAKE_ERROR_USER_ABORTED;
			}
			if (p_bake_ao) {
				apply_ao_slice(s);
			}
			for (int coefficient = 0; coefficient < light_coefficients; coefficient++) {
				if (!staged_light.store(s * light_coefficients + coefficient, rd->texture_get_data(light_accum_tex, coefficient))) {
					return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
				}
			}
		}
		const uint64_t indirect_total_usec = OS::get_singleton()->get_ticks_usec() - indirect_start_time;
		const uint64_t indirect_other_usec = indirect_total_usec - indirect_dispatch_wait_usec - indirect_progress_usec;
		print_verbose(vformat("Lightmapper indirect end: total=%.3fs, dispatch_wait=%.3fs, progress=%.3fs, other=%.3fs, dispatches=%d, submissions=%d, bake_tracked=%s, renderer_tracked=%s.",
				double(indirect_total_usec) / 1e6, double(indirect_dispatch_wait_usec) / 1e6, double(indirect_progress_usec) / 1e6, double(indirect_other_usec) / 1e6, count, submissions,
				String::humanize_size(rd->get_memory_usage(RenderingDevice::MEMORY_TOTAL)), String::humanize_size(renderer_tracked_memory())));
	}

	rt_active_regions.clear();
	rt_active_region_counts.clear();

	/* LIGHTPROBES */

	RID light_probe_buffer;

	if (probe_positions.size()) {
		light_probe_buffer = rd->storage_buffer_create(sizeof(float) * 4 * 9 * probe_positions.size());

		if (p_step_function) {
			if (p_step_function(0.7, RTR("Baking light probes"), p_bake_userdata, true)) {
				return BAKE_ERROR_USER_ABORTED;
			}
		}

		Vector<RD::Uniform> uniforms;
		{
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.binding = 0;
				u.append_id(light_probe_buffer);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 1;
				u.append_id(light_source_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 2;
				u.append_id(light_environment_tex);
				uniforms.push_back(u);
			}

			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 6;
				u.append_id(area_light_atlas_tex);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.binding = 9;
				u.append_id(env_cdf_buffer);
				uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_STORAGE_BUFFER;
				u.binding = 11;
				u.append_id(emissive_cdf_buffer);
				uniforms.push_back(u);
			}
		}
		RID light_probe_uniform_set = rd->uniform_set_create(uniforms, compute_shader_light_probes, 1);

		switch (p_quality) {
			case BAKE_QUALITY_LOW: {
				push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/low_quality_probe_ray_count");
			} break;
			case BAKE_QUALITY_MEDIUM: {
				push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/medium_quality_probe_ray_count");
			} break;
			case BAKE_QUALITY_HIGH: {
				push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/high_quality_probe_ray_count");
			} break;
			case BAKE_QUALITY_ULTRA: {
				push_constant.ray_count = GLOBAL_GET("rendering/lightmapping/bake_quality/ultra_quality_probe_ray_count");
			} break;
		}

		push_constant.ray_count = CLAMP(push_constant.ray_count, 16u, 8192u);
		push_constant.probe_count = probe_positions.size();

		int max_rays = GLOBAL_GET("rendering/lightmapping/bake_performance/max_rays_per_probe_pass");
		int ray_iterations = Math::division_round_up((int32_t)push_constant.ray_count, max_rays);

		for (int i = 0; i < ray_iterations; i++) {
			RD::ComputeListID compute_list = rd->compute_list_begin();
			rd->compute_list_bind_compute_pipeline(compute_list, compute_shader_light_probes_pipeline);
			rd->compute_list_bind_uniform_set(compute_list, compute_base_uniform_set, 0);
			rd->compute_list_bind_uniform_set(compute_list, light_probe_uniform_set, 1);

			push_constant.ray_from = i * max_rays;
			push_constant.ray_to = MIN((i + 1) * max_rays, int32_t(push_constant.ray_count));
			rd->compute_list_set_push_constant(compute_list, &push_constant, sizeof(PushConstant));
			rd->compute_list_dispatch(compute_list, Math::division_round_up((int)probe_positions.size(), 64), 1, 1);

			rd->compute_list_end(); //done
			const bool flush_submission = (i + 1) % passes_per_submit == 0 || i + 1 == ray_iterations;
			if (flush_submission) {
				rd->submit();
				rd->sync();
			}

			if (p_step_function && flush_submission) {
				int percent = (i + 1) * 100 / ray_iterations;
				float p = float(i + 1) / ray_iterations * 0.1;
				if (p_step_function(0.7 + p, vformat(RTR("Integrating light probes %d%%"), percent), p_bake_userdata, false)) {
					return BAKE_ERROR_USER_ABORTED;
				}
			}
		}
	}

	if (probe_positions.size() > 0) {
		probe_values.resize(probe_positions.size() * 9);
		Vector<uint8_t> probe_data = rd->buffer_get_data(light_probe_buffer);
		ERR_FAIL_COND_V(uint64_t(probe_data.size()) != uint64_t(probe_values.size()) * sizeof(Color), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);
		memcpy(probe_values.ptrw(), probe_data.ptr(), probe_data.size());
		rd->free_rid(light_probe_buffer);
		// Dering: Lanczos sigma window sinc(l / 4) per band (Sloan, "Stupid Spherical Harmonics Tricks"), so strongly directional light doesn't leave negative lobes.
		const float sh_band_window[9] = { 1.0f, 0.900316f, 0.900316f, 0.900316f, 0.63662f, 0.63662f, 0.63662f, 0.63662f, 0.63662f };
		Color *probe_values_ptrw = probe_values.ptrw();
		for (int i = 0; i < probe_values.size(); i++) {
			probe_values_ptrw[i] *= sh_band_window[i % 9];
		}

#ifdef DEBUG_TEXTURES
		{
			Ref<Image> img2 = Image::create_from_data(probe_values.size(), 1, false, Image::FORMAT_RGBAF, probe_data);
			img2->save_exr("res://6_lightprobes.exr", false);
		}
#endif
	}

	if (!p_bake_lightmaps) {
		return BAKE_OK;
	}

	// Emission and direct-light lookup have no consumers after indirect lighting
	// and probes. Keep a tiny emission binding for post-processing shader layouts.
	free_base_uniform_sets();
	if (light_source_tex.is_valid()) {
		rd->free_rid(light_source_tex);
		light_source_tex = RID();
	}
	if (emission_array_tex.is_valid()) {
		rd->free_rid(emission_array_tex);
	}
	emission_array_tex = create_dummy_material_texture(RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32);
	set_base_texture(9, emission_array_tex);
	if (emission_array_tex.is_null() || !recreate_base_uniform_sets()) {
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	if (ao_uniform_set.is_valid()) {
		rd->free_rid(ao_uniform_set);
	}
	staged_direct.clear();
	rd->free_rid(direct_light_tex);
	direct_light_tex = RID();

	/* DENOISE */

	// Replace the placeholder with one reusable post-processing slice.
	if (light_accum_tex2.is_valid()) {
		rd->free_rid(light_accum_tex2);
	}
	{
		RD::TextureFormat scratch_format = rd->texture_get_format(light_accum_tex);
		scratch_format.array_layers = p_bake_sh ? 4 : 1;
		scratch_format.usage_bits |= RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
		light_accum_tex2 = rd->texture_create(scratch_format, RD::TextureView());
		if (light_accum_tex2.is_null()) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
	}

	if (p_bake_sh) {
		for (int slice = 0; slice < atlas_slices; slice++) {
			if (!load_staged_light_slice(slice, light_accum_tex)) {
				return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
			BakeError error = _pack_l1(rd, compute_shader, base_uniforms, push_constant, light_accum_tex, light_accum_tex2, atlas_size, 1);
			if (unlikely(error != BAKE_OK) || !store_staged_light_slice(slice, light_accum_tex)) {
				return error != BAKE_OK ? error : BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
		}
	}

	if (p_use_denoiser) {
		if (p_step_function) {
			if (p_step_function(0.8, RTR("Denoising"), p_bake_userdata, true)) {
				return BAKE_ERROR_USER_ABORTED;
			}
		}

		{
			BakeError error = BAKE_OK;
			if (denoiser == 1) {
				// These resources have finished their part of the bake. Releasing them
				// before starting the external process leaves substantially more VRAM
				// available when OIDN runs on the same physical GPU.
				auto free_texture_before_oidn = [&](RID &p_texture) {
					if (p_texture.is_valid()) {
						rd->free_rid(p_texture);
						p_texture = RID();
					}
				};

				// Spill the large arrays outside the importable project tree. Keep the
				// shared shader resources for dilation and seam blending after OIDN.
				struct StoredTexture {
					RID *rid;
					bool preserve;
					RD::TextureFormat format;
					String path;
				};
				Vector<StoredTexture> stored_textures;
				Vector<String> temporary_files;
				const String cache_prefix = EditorPaths::get_singleton()->get_cache_dir().path_join(vformat("oidn_bake_%d_", OS::get_singleton()->get_process_id()));
				auto remove_temporary_files = [&]() {
					for (const String &path : temporary_files) {
						DirAccess::remove_absolute(path);
					}
				};
				auto store_texture = [&](RID &p_texture, const String &p_name, bool p_preserve = true) -> bool {
					if (p_texture.is_null()) {
						return true;
					}
					StoredTexture stored = { &p_texture, p_preserve, rd->texture_get_format(p_texture), cache_prefix + p_name };
					for (uint32_t layer = 0; p_preserve && layer < stored.format.array_layers; layer++) {
						const String path = stored.path + itos(layer);
						temporary_files.push_back(path);
						Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
						if (file.is_null() || !file->store_buffer(rd->texture_get_data(p_texture, layer))) {
							return false;
						}
					}
					stored_textures.push_back(stored);
					free_texture_before_oidn(p_texture);
					return true;
				};
				RD::TextureFormat normal_format = rd->texture_get_format(normal_tex);
				normal_format.array_layers = 1;
				oidn_normal_tex = rd->texture_create(normal_format, RD::TextureView());
				if (oidn_normal_tex.is_null()) {
					return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
				}
				// Keep one complete source coefficient resident while padding every
				// destination. Staged outputs cannot contaminate later source reads.
				RD::TextureFormat source_format = rd->texture_get_format(light_accum_tex);
				source_format.array_layers = atlas_slices;
				source_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
				RID oidn_light_source_tex = rd->texture_create(source_format, RD::TextureView());
				if (oidn_light_source_tex.is_null()) {
					return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
				}
				if (p_bake_shadowmask) {
					SWAP(shadowmask_tex, shadowmask_tex2);
				}
				for (int coefficient = 0; coefficient < light_coefficients && error == BAKE_OK; coefficient++) {
					for (int slice = 0; slice < atlas_slices; slice++) {
						if (rd->texture_update(oidn_light_source_tex, slice, staged_light.load(slice * light_coefficients + coefficient)) != OK) {
							error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
							break;
						}
					}
					if (error != BAKE_OK) {
						break;
					}
					auto process_oidn_slice = [&](int p_slice, RID p_margin_tex) -> BakeError {
						BakeError pad_error = _pad_oidn_slice(rd, compute_shader, base_uniforms, push_constant, oidn_light_source_tex, light_accum_tex, p_margin_tex, mesh_tex, atlas_size, p_slice, coefficient, p_slice);
						if (pad_error != BAKE_OK) {
							return pad_error;
						}
						if (!staged_light.store(p_slice * light_coefficients + coefficient, rd->texture_get_data(light_accum_tex, coefficient))) {
							return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
						}
						// Normal context and shadowmask are independent of SH coefficient.
						if (coefficient == 0) {
							if (p_bake_shadowmask) {
								pad_error = _pad_oidn_slice(rd, compute_shader, base_uniforms, push_constant, shadowmask_tex2, shadowmask_tex, p_margin_tex, mesh_tex, atlas_size, p_slice, p_slice, p_slice);
								if (pad_error != BAKE_OK) {
									return pad_error;
								}
							}
							// Export before reusing the normal layer for the next destination.
							const String path = cache_prefix + "normal_" + itos(p_slice);
							temporary_files.push_back(path);
							Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
							if (file.is_null() || !file->store_buffer(rd->texture_get_data(oidn_normal_tex, 0))) {
								ERR_FAIL_V_MSG(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES, "Could not save temporary OIDN normal images.");
							}
						}
						return BAKE_OK;
					};
					error = _prepare_oidn_margins(rd, base_uniforms, mesh_tex, normal_tex, unocclude_tex, atlas_size, slice_seam_count, slice_seam_sources, p_denoiser_range + 3, oidn_normal_tex, prepare_geometry_slice, process_oidn_slice, p_step_function, p_bake_userdata);
				}
				rd->free_rid(oidn_light_source_tex);
				free_texture_before_oidn(oidn_normal_tex);
				if (error != BAKE_OK) {
					remove_temporary_files();
					return error;
				}
				free_texture_before_oidn(light_source_tex);
				free_texture_before_oidn(light_environment_tex);
				free_texture_before_oidn(area_light_atlas_tex);
				rd->submit();
				rd->sync();

				// The material atlases are only needed while tracing rays. Destroy the
				// uniform sets which reference them, then replace them with tiny dummy
				// textures after OIDN for the post-processing shader layouts.
				free_base_uniform_sets();
				free_texture_before_oidn(albedo_array_tex);
				free_texture_before_oidn(emission_array_tex);
				free_texture_before_oidn(position_tex);
				free_texture_before_oidn(unocclude_tex);
				free_texture_before_oidn(normal_tex);
				if (p_step_function && p_step_function(0.8, RTR("Saving temporary denoiser images"), p_bake_userdata, true)) {
					remove_temporary_files();
					return BAKE_ERROR_USER_ABORTED;
				}
				if (!store_texture(light_accum_tex, "light_working_", false) || !store_texture(light_accum_tex2, "scratch_", false) ||
						!store_texture(mesh_tex, "mesh_") || !store_texture(invalid_samples_tex, "invalid_") ||
						!store_texture(shadowmask_tex, "shadow_") || !store_texture(shadowmask_tex2, "shadow_scratch_", false)) {
					remove_temporary_files();
					ERR_FAIL_V_MSG(BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES, "Could not save temporary OIDN images.");
				}
				rd->submit();
				rd->sync();
				String oidn_device_for_bake = oidn_device;
				int oidn_max_memory_mb = 0;
				if (oidn_device_for_bake != "cpu") {
					const uint64_t gpu_budget = rd->get_memory_budget();
					RenderingDevice *main_device = RenderingDevice::get_singleton();
					const uint64_t renderer_usage = main_device != nullptr && main_device != rd ? main_device->get_memory_usage(RenderingDevice::MEMORY_TOTAL) : 0;
					const uint64_t bake_usage = rd->get_memory_usage(RenderingDevice::MEMORY_TOTAL);
					const uint64_t available_gpu = gpu_budget > renderer_usage + bake_usage ? gpu_budget - renderer_usage - bake_usage : 0;
					// OIDN's CUDA/SYCL/HIP filters need substantially more than their input
					// images. Use a conservative fixed reserve plus a resolution-dependent
					// working set, based on observed RTLightmap behavior.
					const uint64_t estimated_oidn_gpu = uint64_t(2) * 1024 * 1024 * 1024 + uint64_t(atlas_size.width) * uint64_t(atlas_size.height) * 64;
					if (gpu_budget != 0 && available_gpu < estimated_oidn_gpu) {
						// Keep OIDN on the GPU with a tiled scratch budget: half of what is left after its three float3 images.
						const uint64_t image_buffers = uint64_t(3) * atlas_size.width * atlas_size.height * 3 * sizeof(float);
						const uint64_t scratch_mb = available_gpu > image_buffers ? (available_gpu - image_buffers) / 2 / (1024 * 1024) : 0;
						if (scratch_mb >= 128) {
							oidn_max_memory_mb = int(MIN(scratch_mb, uint64_t(1024)));
							WARN_PRINT(vformat("OIDN limited to a %d MB tiled budget: estimated GPU memory needed %s, available budget %s.", oidn_max_memory_mb, String::humanize_size(estimated_oidn_gpu), String::humanize_size(available_gpu)));
						} else {
							oidn_device_for_bake = "cpu";
							WARN_PRINT(vformat("OIDN switched to CPU: estimated GPU memory needed %s, available budget %s.", String::humanize_size(estimated_oidn_gpu), String::humanize_size(available_gpu)));
						}
					}
				}
				error = _denoise_oidn(staged_light.prefix, cache_prefix + "normal_", atlas_size, atlas_slices, p_bake_sh, false, oidn_path, oidn_device_for_bake, p_step_function, p_bake_userdata, oidn_max_memory_mb);
				if (error == BAKE_OK && p_bake_shadowmask) {
					error = _denoise_oidn(cache_prefix + "shadow_", cache_prefix + "normal_", atlas_size, atlas_slices, false, true, oidn_path, oidn_device_for_bake, p_step_function, p_bake_userdata, oidn_max_memory_mb);
				}
				if (error == BAKE_OK) {
					// Restore arrays only after the external process has released its GPU memory.
					for (const StoredTexture &stored : stored_textures) {
						RD::TextureFormat restored_format = stored.format;
						restored_format.usage_bits |= RD::TEXTURE_USAGE_CAN_UPDATE_BIT;
						*stored.rid = rd->texture_create(restored_format, RD::TextureView());
						if (stored.rid->is_null()) {
							error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
							break;
						}
						for (uint32_t layer = 0; stored.preserve && layer < stored.format.array_layers; layer++) {
							if (rd->texture_update(*stored.rid, layer, FileAccess::get_file_as_bytes(stored.path + itos(layer))) != OK) {
								error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
								break;
							}
						}
						if (error != BAKE_OK) {
							break;
						}
					}
				}
				if (error == BAKE_OK) {
					albedo_array_tex = create_dummy_material_texture(RD::DATA_FORMAT_R8G8B8A8_UNORM);
					emission_array_tex = create_dummy_material_texture(RD::DATA_FORMAT_B10G11R11_UFLOAT_PACK32);
					if (albedo_array_tex.is_null() || emission_array_tex.is_null()) {
						error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
					} else {
						set_base_texture(8, albedo_array_tex);
						set_base_texture(9, emission_array_tex);
						if (!recreate_base_uniform_sets()) {
							error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
						}
					}
				}
				remove_temporary_files();
			} else {
				// JNLM (built-in).
				for (int slice = 0; slice < atlas_slices && error == BAKE_OK; slice++) {
					if (!load_staged_light_slice(slice, light_accum_tex)) {
						error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
						break;
					}
					prepare_geometry_slice(slice);
					error = _denoise_slice(rd, compute_shader, base_uniforms, push_constant, light_accum_tex, normal_tex, light_accum_tex2, unocclude_tex, p_denoiser_strength, p_denoiser_range, atlas_size, 0, slice, atlas_slices, p_bake_sh, p_step_function, p_bake_userdata);
					if (error == BAKE_OK && !store_staged_light_slice(slice, light_accum_tex)) {
						error = BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
					}
				}
			}
			if (unlikely(error != BAKE_OK)) {
				return error;
			}
		}

		if (p_bake_shadowmask && denoiser != 1) {
			BakeError error = BAKE_OK;
			for (int slice = 0; slice < atlas_slices && error == BAKE_OK; slice++) {
				prepare_geometry_slice(slice);
				error = _denoise_slice(rd, compute_shader, base_uniforms, push_constant, shadowmask_tex, normal_tex, shadowmask_tex2, unocclude_tex, p_denoiser_strength, p_denoiser_range, atlas_size, slice, slice, atlas_slices, false, p_step_function, p_bake_userdata);
			}
			if (unlikely(error != BAKE_OK)) {
				return error;
			}
		}
		if (oidn_normal_tex.is_valid()) {
			rd->free_rid(oidn_normal_tex);
			oidn_normal_tex = RID();
		}
	}

	// Last unocclusion query was in denoising/context preparation above.
	// Dilation and seams use shader-specific sets without tracing descriptors.
	free_base_uniform_sets();
	for (int index = base_uniforms.size() - 1; index >= 0; index--) {
		const int binding = base_uniforms[index].binding;
		if (binding == 3 || binding == 4 || binding == 6 || binding == 7 || binding == 12 || binding == 13 || binding == 16 || binding == 17) {
			base_uniforms.remove_at(index);
		}
	}
	raytracing.clear(rd);
	for (RID *resource : { &lights_buffer, &probe_positions_buffer, &triangle_indices_buffer, &cluster_indices_buffer, &cluster_aabbs_buffer, &grid_texture }) {
		if (resource->is_valid()) {
			rd->free_rid(*resource);
			*resource = RID();
		}
	}

	// Albedo is no longer needed after denoising.
	{
		// Albedo is needed by the built-in denoiser, but not by dilation or seams.
		free_base_uniform_sets();
		if (albedo_array_tex.is_valid()) {
			rd->free_rid(albedo_array_tex);
		}
		albedo_array_tex = create_dummy_material_texture(RD::DATA_FORMAT_R8G8B8A8_UNORM);
		set_base_texture(8, albedo_array_tex);
		if (albedo_array_tex.is_null()) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
	}

	/* DILATE */

	{
		for (int slice = 0; slice < atlas_slices; slice++) {
			if (!load_staged_light_slice(slice, light_accum_tex)) {
				return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
			BakeError error = _dilate(rd, compute_shader, base_uniforms, push_constant, light_accum_tex, light_accum_tex2, atlas_size, light_coefficients);
			if (unlikely(error != BAKE_OK) || !store_staged_light_slice(slice, light_accum_tex)) {
				return error != BAKE_OK ? error : BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
			}
		}

		if (p_bake_shadowmask) {
			BakeError error = _dilate(rd, compute_shader, base_uniforms, push_constant, shadowmask_tex, shadowmask_tex2, atlas_size, atlas_slices);
			if (unlikely(error != BAKE_OK)) {
				return error;
			}
		}
	}

#ifdef DEBUG_TEXTURES

	for (int i = 0; i < atlas_slices * (p_bake_sh ? 4 : 1); i++) {
		Vector<uint8_t> s = staged_light.load(i);
		Ref<Image> img = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH, s);
		img->save_exr("res://4_light_secondary_" + itos(i) + ".exr", false);
	}
#endif

	/* BLEND SEAMS */
	//shaders
	Ref<RDShaderFile> blendseams_shader;
	blendseams_shader.instantiate();
	err = blendseams_shader->parse_versions_from_text(lm_blendseams_shader_glsl);
	if (err != OK) {
		blendseams_shader->print_errors("blendseams_shader");
	}
	ERR_FAIL_COND_V(err != OK, BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	RID blendseams_line_raster_shader = rd->shader_create_from_spirv(blendseams_shader->get_spirv_stages("lines"));

	ERR_FAIL_COND_V(blendseams_line_raster_shader.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	RID blendseams_triangle_raster_shader = rd->shader_create_from_spirv(blendseams_shader->get_spirv_stages("triangles"));

	ERR_FAIL_COND_V(blendseams_triangle_raster_shader.is_null(), BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES);

	// Set formats are shader-specific even when their source includes match.
	RID blendseams_line_base_uniform = rd->uniform_set_create(base_uniforms, blendseams_line_raster_shader, 0);
	RID blendseams_triangle_base_uniform = rd->uniform_set_create(base_uniforms, blendseams_triangle_raster_shader, 0);
	if (blendseams_line_base_uniform.is_null() || blendseams_triangle_base_uniform.is_null()) {
		return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
	}

	{
		const int subslices = p_bake_sh ? 4 : 1;
		RD::TextureFormat seam_source_format = rd->texture_get_format(light_accum_tex);
		seam_source_format.array_layers = atlas_slices;
		seam_source_format.usage_bits = RD::TEXTURE_USAGE_SAMPLING_BIT | RD::TEXTURE_USAGE_CAN_UPDATE_BIT | RD::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		RID seam_source_tex = rd->texture_create(seam_source_format, RD::TextureView());
		if (seam_source_tex.is_null()) {
			return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
		}
		Vector<RID> framebuffers;
		for (int i = 0; i < subslices; i++) {
			RID slice_tex = rd->texture_create_shared_from_slice(RD::TextureView(), light_accum_tex2, i, 0);
			Vector<RID> fb;
			fb.push_back(slice_tex);
			fb.push_back(raster_depth_buffer);
			framebuffers.push_back(rd->framebuffer_create(fb));
		}

		Vector<RD::Uniform> line_uniforms;
		{
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 0;
				u.append_id(seam_source_tex);
				line_uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 1;
				u.append_id(invalid_samples_tex);
				line_uniforms.push_back(u);
			}
			{
				RD::Uniform u;
				u.uniform_type = RD::UNIFORM_TYPE_TEXTURE;
				u.binding = 2;
				u.append_id(mesh_tex);
				line_uniforms.push_back(u);
			}
		}

		RID blendseams_line_raster_uniform = rd->uniform_set_create(line_uniforms, blendseams_line_raster_shader, 1);
		Vector<RD::Uniform> triangle_uniforms;
		triangle_uniforms.push_back(line_uniforms[0]);
		RID blendseams_triangle_raster_uniform = rd->uniform_set_create(triangle_uniforms, blendseams_triangle_raster_shader, 1);

		RD::PipelineColorBlendState bs = RD::PipelineColorBlendState::create_blend(1);
		bs.attachments.write[0].src_alpha_blend_factor = RD::BLEND_FACTOR_ZERO;
		bs.attachments.write[0].dst_alpha_blend_factor = RD::BLEND_FACTOR_ONE;

		RD::PipelineDepthStencilState ds;
		ds.enable_depth_test = true;
		ds.enable_depth_write = true;
		ds.depth_compare_operator = RD::COMPARE_OP_LESS; //so it does not render same pixel twice, this avoids wrong blending

		RID blendseams_line_raster_pipeline = rd->render_pipeline_create(blendseams_line_raster_shader, rd->framebuffer_get_format(framebuffers[0]), RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_LINES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(), ds, bs, 0);
		RID blendseams_triangle_raster_pipeline = rd->render_pipeline_create(blendseams_triangle_raster_shader, rd->framebuffer_get_format(framebuffers[0]), RD::INVALID_FORMAT_ID, RD::RENDER_PRIMITIVE_TRIANGLES, RD::PipelineRasterizationState(), RD::PipelineMultisampleState(), ds, bs, 0);

		Vector<uint32_t> seam_offsets;
		Vector<uint32_t> triangle_offsets;
		seam_offsets.resize(atlas_slices);
		triangle_offsets.resize(atlas_slices);
		uint32_t seam_offset = 0;
		uint32_t triangle_offset = 0;
		for (int slice = 0; slice < atlas_slices; slice++) {
			seam_offsets.write[slice] = seam_offset;
			triangle_offsets.write[slice] = triangle_offset;
			seam_offset += slice_seam_count[slice];
			triangle_offset += slice_triangle_count[slice];
		}

		Vector<Ref<Image>> seamed_images;
		seamed_images.resize(atlas_slices * subslices);
		for (int k = 0; k < subslices; k++) {
			for (int source_slice = 0; source_slice < atlas_slices; source_slice++) {
				if (rd->texture_update(seam_source_tex, source_slice, staged_light.load(source_slice * subslices + k)) != OK) {
					rd->free_rid(seam_source_tex);
					return BAKE_ERROR_LIGHTMAP_CANT_PRE_BAKE_MESHES;
				}
			}
			for (int i = 0; i < atlas_slices; i++) {
				rd->texture_copy(seam_source_tex, light_accum_tex2, Vector3(), Vector3(), Vector3(atlas_size.width, atlas_size.height, 1), 0, 0, i, k);

				if (slice_seam_count[i] == 0) {
					Vector<uint8_t> data = rd->texture_get_data(light_accum_tex2, k);
					Ref<Image> image = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH, data);
					image->convert(Image::FORMAT_RGBH);
					seamed_images.write[i * subslices + k] = image;
					continue;
				}

				RasterSeamsPushConstant seams_push_constant;
				seams_push_constant.slice = uint32_t(i);
				seams_push_constant.subslices = 1;
				seams_push_constant.pad = lighting_ray_count;
				// Store the current subslice in the breadcrumb.
				RD::DrawListID draw_list = rd->draw_list_begin(framebuffers[k], RD::DRAW_CLEAR_DEPTH, Vector<Color>(), 1.0f, 0, Rect2(), RDD::BreadcrumbMarker::LIGHTMAPPER_PASS | seams_push_constant.slice);

				rd->draw_list_bind_uniform_set(draw_list, blendseams_line_base_uniform, 0);
				rd->draw_list_bind_uniform_set(draw_list, blendseams_line_raster_uniform, 1);

				const int uv_offset_count = 9;
				static const Vector3 uv_offsets[uv_offset_count] = {
					Vector3(0, 0, 0.5),
					Vector3(0, 1, 0.2),
					Vector3(0, -1, 0.2),
					Vector3(1, 0, 0.2),
					Vector3(-1, 0, 0.2),
					Vector3(-1, -1, 0.1),
					Vector3(1, -1, 0.1),
					Vector3(1, 1, 0.1),
					Vector3(-1, 1, 0.1),
				};

				/* step 1 use lines to blend the edges */
				{
					seams_push_constant.base_index = seam_offsets[i];
					rd->draw_list_bind_render_pipeline(draw_list, blendseams_line_raster_pipeline);
					seams_push_constant.uv_offset[0] = uv_offsets[0].x / float(atlas_size.width);
					seams_push_constant.uv_offset[1] = uv_offsets[0].y / float(atlas_size.height);
					seams_push_constant.blend = uv_offsets[0].z;

					rd->draw_list_set_push_constant(draw_list, &seams_push_constant, sizeof(RasterSeamsPushConstant));
					rd->draw_list_draw(draw_list, false, 1, slice_seam_count[i] * 2);
				}

				/* step 2 use triangles to mask the interior */

				{
					seams_push_constant.base_index = triangle_offsets[i];
					rd->draw_list_bind_render_pipeline(draw_list, blendseams_triangle_raster_pipeline);
					rd->draw_list_bind_uniform_set(draw_list, blendseams_triangle_base_uniform, 0);
					rd->draw_list_bind_uniform_set(draw_list, blendseams_triangle_raster_uniform, 1);
					seams_push_constant.blend = 0; //do not draw them, just fill the z-buffer so its used as a mask

					rd->draw_list_set_push_constant(draw_list, &seams_push_constant, sizeof(RasterSeamsPushConstant));
					rd->draw_list_draw(draw_list, false, 1, slice_triangle_count[i] * 3);
				}
				/* step 3 blend around the triangle */

				rd->draw_list_bind_render_pipeline(draw_list, blendseams_line_raster_pipeline);
				rd->draw_list_bind_uniform_set(draw_list, blendseams_line_base_uniform, 0);
				rd->draw_list_bind_uniform_set(draw_list, blendseams_line_raster_uniform, 1);

				for (int j = 1; j < uv_offset_count; j++) {
					seams_push_constant.base_index = seam_offsets[i];
					seams_push_constant.uv_offset[0] = uv_offsets[j].x / float(atlas_size.width);
					seams_push_constant.uv_offset[1] = uv_offsets[j].y / float(atlas_size.height);
					seams_push_constant.blend = uv_offsets[j].z;

					rd->draw_list_set_push_constant(draw_list, &seams_push_constant, sizeof(RasterSeamsPushConstant));
					rd->draw_list_draw(draw_list, false, 1, slice_seam_count[i] * 2);
				}
				rd->draw_list_end();
				Vector<uint8_t> data = rd->texture_get_data(light_accum_tex2, k);
				Ref<Image> image = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBAH, data);
				image->convert(Image::FORMAT_RGBH);
				seamed_images.write[i * subslices + k] = image;
			}
		}
		for (const Ref<Image> &image : seamed_images) {
			lightmap_textures.push_back(image);
		}
		rd->free_rid(seam_source_tex);
	}

#ifdef DEBUG_TEXTURES

	for (int i = 0; i < lightmap_textures.size(); i++) {
		lightmap_textures[i]->save_exr("res://5_blendseams" + itos(i) + ".exr", false);
	}
#endif

	if (p_step_function) {
		p_step_function(0.9, RTR("Retrieving textures"), p_bake_userdata, true);
	}

	if (p_bake_shadowmask) {
		for (int i = 0; i < atlas_slices; i++) {
			Vector<uint8_t> s = rd->texture_get_data(shadowmask_tex, i);
			Ref<Image> img = Image::create_from_data(atlas_size.width, atlas_size.height, false, Image::FORMAT_RGBA8, s);
			img->convert(Image::FORMAT_R8);
			shadowmask_textures.push_back(img);
		}
	}

	return BAKE_OK;
}

void LightmapperRD::stitch_seams(const Vector<Ref<Image>> &p_slices) {
	if (p_slices.is_empty() || seams_to_stitch.is_empty()) {
		return;
	}
	// The GPU seam pass blends texels near seams; this makes the samples the renderer takes on both sides match.
	LightmapSeamStitcher stitcher;
	stitcher.atlas_size = p_slices[0]->get_size();
	stitcher.bicubic = GLOBAL_GET("rendering/lightmapping/lightmap_gi/use_bicubic_filter");
	for (const Seam &seam : seams_to_stitch) {
		ERR_CONTINUE(int(seam.slice) >= p_slices.size() || int(seam.src_slice) >= p_slices.size());
		const Vector2 dst[2] = { Vector2(seam.dst_uv[0], seam.dst_uv[1]), Vector2(seam.dst_uv[2], seam.dst_uv[3]) };
		const Vector2 src[2] = { Vector2(seam.src_uv[0], seam.src_uv[1]), Vector2(seam.src_uv[2], seam.src_uv[3]) };
		stitcher.add_seam(dst, seam.slice, src, seam.src_slice);
	}
	const uint64_t width = stitcher.atlas_size.width;
	const uint64_t slice_texels = width * uint64_t(stitcher.atlas_size.height);
	LocalVector<Vector3> values;
	values.resize(stitcher.texels.size());
	for (uint32_t i = 0; i < stitcher.texels.size(); i++) {
		const uint64_t key = stitcher.texels[i];
		const Color c = p_slices[int(key / slice_texels)]->get_pixel(int((key % slice_texels) % width), int((key % slice_texels) / width));
		values[i] = Vector3(c.r, c.g, c.b);
	}
	stitcher.solve(values);
	for (uint32_t i = 0; i < stitcher.texels.size(); i++) {
		const uint64_t key = stitcher.texels[i];
		const Ref<Image> &image = p_slices[int(key / slice_texels)];
		const int x = int((key % slice_texels) % width);
		const int y = int((key % slice_texels) / width);
		const Vector3 v = values[i].max(Vector3()); // Light and shadow can't be negative.
		Color c = image->get_pixel(x, y); // Keep alpha.
		c.r = v.x;
		c.g = v.y;
		c.b = v.z;
		image->set_pixel(x, y, c);
	}
}

int LightmapperRD::get_bake_texture_count() const {
	return lightmap_textures.size();
}

Ref<Image> LightmapperRD::get_bake_texture(int p_index) const {
	ERR_FAIL_INDEX_V(p_index, lightmap_textures.size(), Ref<Image>());
	return lightmap_textures[p_index];
}

int LightmapperRD::get_shadowmask_texture_count() const {
	return shadowmask_textures.size();
}

Ref<Image> LightmapperRD::get_shadowmask_texture(int p_index) const {
	ERR_FAIL_INDEX_V(p_index, shadowmask_textures.size(), Ref<Image>());
	return shadowmask_textures[p_index];
}

int LightmapperRD::get_bake_mesh_count() const {
	return mesh_instances.size();
}

Variant LightmapperRD::get_bake_mesh_userdata(int p_index) const {
	ERR_FAIL_INDEX_V(p_index, mesh_instances.size(), Variant());
	return mesh_instances[p_index].data.userdata;
}

Rect2 LightmapperRD::get_bake_mesh_uv_scale(int p_index) const {
	ERR_FAIL_COND_V(lightmap_textures.is_empty(), Rect2());
	Rect2 uv_ofs;
	Vector2 atlas_size = Vector2(lightmap_textures[0]->get_width(), lightmap_textures[0]->get_height());
	uv_ofs.position = Vector2(mesh_instances[p_index].offset) / atlas_size;
	uv_ofs.size = Vector2(mesh_instances[p_index].data.lightmap_size) / atlas_size;
	return uv_ofs;
}

int LightmapperRD::get_bake_mesh_texture_slice(int p_index) const {
	ERR_FAIL_INDEX_V(p_index, mesh_instances.size(), Variant());
	return mesh_instances[p_index].slice;
}

int LightmapperRD::get_bake_probe_count() const {
	return probe_positions.size();
}

Vector3 LightmapperRD::get_bake_probe_point(int p_probe) const {
	ERR_FAIL_INDEX_V(p_probe, probe_positions.size(), Variant());
	return Vector3(probe_positions[p_probe].position[0], probe_positions[p_probe].position[1], probe_positions[p_probe].position[2]);
}

Vector<Color> LightmapperRD::get_bake_probe_sh(int p_probe) const {
	ERR_FAIL_INDEX_V(p_probe, probe_positions.size(), Vector<Color>());
	Vector<Color> ret;
	ret.resize(9);
	memcpy(ret.ptrw(), &probe_values[p_probe * 9], sizeof(Color) * 9);
	return ret;
}

LightmapperRD::LightmapperRD() {
}
