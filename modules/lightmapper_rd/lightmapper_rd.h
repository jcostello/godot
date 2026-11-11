/**************************************************************************/
/*  lightmapper_rd.h                                                      */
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

#pragma once

#include "core/templates/local_vector.h"
#include "scene/3d/lightmapper.h"
#include "servers/rendering/rendering_device.h"

#include <functional>

class RenderingDevice;
class RDShaderFile;

class LightmapperRD : public Lightmapper {
	GDCLASS(LightmapperRD, Lightmapper)

	struct BakeParameters {
		float world_size[3] = {};
		float bias = 0.0;

		float to_cell_offset[3] = {};
		int32_t grid_size = 0;

		float to_cell_size[3] = {};
		uint32_t light_count = 0;

		float env_transform[12] = {};

		int32_t atlas_size[2] = {};
		float exposure_normalization = 0.0f;
		uint32_t bounces = 0;

		float bounce_indirect_energy = 0.0f;
		uint32_t shadowmask_light_idx = 0;
		uint32_t transparency_rays = 0;
		float supersampling_factor = 0.0f;

		float ao_distance = 0.0f;
		float ao_strength = 0.0f;
		float ao_power = 1.0f;
		float environment_exposure_multiplier = 1.0f;

		float indirect_sample_clamp = 0.0f;
		uint32_t env_cdf_width = 0; // 0 disables environment importance sampling.
		uint32_t env_cdf_height = 0;
		float adaptive_threshold = 0.0f; // Relative standard error to stop sampling a texel, 0 disables.

		float ao_contact_distance = 0.0f;
		float ao_contact_strength = 0.0f;
		uint32_t emissive_count = 0; // Emissive triangles in the NEE table, 0 disables emissive importance sampling.
		float emissive_probability = 0.0f; // Chance a light sample goes to emissives instead of the environment.
	};

	struct RaytracingResources {
		RID triangle_map_buffer;
		RID tlas;
		Vector<RID> owned_blases;
		Vector<RID> owned_inputs;
		void clear(RenderingDevice *p_rd);
	};

	struct MeshInstance {
		MeshData data;
		int slice = 0;
		Vector2i offset;
		LocalVector<float> emissive_power; // Estimated power per triangle, empty if the mesh doesn't emit.
	};

	struct Light {
		float position[3] = {};
		uint32_t type = LIGHT_TYPE_DIRECTIONAL;
		float direction[3] = {};
		float energy = 0.0;
		float color[3] = {};
		float size = 0.0;
		float range = 0.0;
		float attenuation = 0.0;
		float cos_spot_angle = 0.0;
		float inv_spot_attenuation = 0.0;
		float indirect_energy = 0.0;
		float shadow_blur = 0.0;
		uint32_t static_bake = 0;
		float cos_spot_inner_angle = 2.0f;
		float range_fade_start = -1.0f;
		float range_fade_pad[3] = {};
		float area_width[4] = {};
		float area_height[4] = {};
		float area_texture_rect[4] = {};
		float projector_x[4] = {};
		float projector_y[4] = {};
		float projector_z[4] = {};
		float projector_rect[4] = {};

		bool operator<(const Light &p_light) const {
			return type < p_light.type;
		}
	};

	struct LightMetadata {
		String name;
		uint32_t type = LIGHT_TYPE_DIRECTIONAL;

		bool operator<(const LightMetadata &p_light) const {
			return type < p_light.type;
		}
	};

	struct Vertex {
		float position[3] = {};
		float normal_z = 0.0;
		float uv[2] = {};
		float normal_xy[2] = {};

		bool operator==(const Vertex &p_vtx) const {
			return (position[0] == p_vtx.position[0]) &&
					(position[1] == p_vtx.position[1]) &&
					(position[2] == p_vtx.position[2]) &&
					(uv[0] == p_vtx.uv[0]) &&
					(uv[1] == p_vtx.uv[1]) &&
					(normal_xy[0] == p_vtx.normal_xy[0]) &&
					(normal_xy[1] == p_vtx.normal_xy[1]) &&
					(normal_z == p_vtx.normal_z);
		}
	};

	struct Edge {
		Vector3 a;
		Vector3 b;
		Vector3 na;
		Vector3 nb;
		bool operator==(const Edge &p_seam) const {
			return a == p_seam.a && b == p_seam.b && na == p_seam.na && nb == p_seam.nb;
		}
		Edge() {
		}

		Edge(const Vector3 &p_a, const Vector3 &p_b, const Vector3 &p_na, const Vector3 &p_nb) {
			a = p_a;
			b = p_b;
			na = p_na;
			nb = p_nb;
		}
	};

	struct Probe {
		float position[4] = {};
	};

	Vector<Probe> probe_positions;

	struct EdgeHash {
		_FORCE_INLINE_ static uint32_t hash(const Edge &p_edge) {
			uint32_t h = hash_murmur3_one_float(p_edge.a.x);
			h = hash_murmur3_one_float(p_edge.a.y, h);
			h = hash_murmur3_one_float(p_edge.a.z, h);
			h = hash_murmur3_one_float(p_edge.b.x, h);
			h = hash_murmur3_one_float(p_edge.b.y, h);
			h = hash_murmur3_one_float(p_edge.b.z, h);
			return h;
		}
	};
	struct EdgeUV2 {
		Vector2 a;
		Vector2 b;
		bool operator==(const EdgeUV2 &p_uv2) const {
			return a == p_uv2.a && b == p_uv2.b;
		}
		bool seam_found = false;
		uint32_t users = 1;
		Vector3 opposite_vertex;
		Vector3 opposite_normal;
		Vector2 opposite_uv;
		EdgeUV2(Vector2 p_a, Vector2 p_b) {
			a = p_a;
			b = p_b;
		}
		EdgeUV2() {}
	};

	struct Seam {
		// Directed UV segment, matching the std430 layout in lm_common_inc.glsl.
		float src_uv[4] = {};
		float dst_uv[4] = {};
		uint32_t slice = 0;
		uint32_t src_slice = 0;
		uint32_t mesh = 0;
		uint32_t src_mesh = 0;
		float opposite_uv[4] = {};
		float uv_transform[2][4] = {};
		float normal[2][4] = {};
		float source_normal[3][4] = {};
		bool operator<(const Seam &p_seam) const {
			return slice < p_seam.slice;
		}
	};

	struct VertexHash {
		_FORCE_INLINE_ static uint32_t hash(const Vertex &p_vtx) {
			uint32_t h = hash_murmur3_one_float(p_vtx.position[0]);
			h = hash_murmur3_one_float(p_vtx.position[1], h);
			h = hash_murmur3_one_float(p_vtx.position[2], h);
			h = hash_murmur3_one_float(p_vtx.uv[0], h);
			h = hash_murmur3_one_float(p_vtx.uv[1], h);
			h = hash_murmur3_one_float(p_vtx.normal_xy[0], h);
			h = hash_murmur3_one_float(p_vtx.normal_xy[1], h);
			h = hash_murmur3_one_float(p_vtx.normal_z, h);
			return hash_fmix32(h);
		}
	};

	struct Triangle {
		uint32_t indices[3] = {};
		uint32_t slice = 0;
		float min_bounds[3] = {};
		uint32_t cull_mode = 0;
		float max_bounds[3] = {};
		uint32_t mesh = 0;
		float alpha_scissor_threshold = -1.0f;
		uint32_t source_triangle = 0;
		float emissive_area_pdf = 0.0f; // Emissive NEE: selection probability / area, 0 if the triangle doesn't emit.
		uint32_t pad = 0; // Match the 16-byte-aligned GLSL std430 array stride.
		bool operator<(const Triangle &p_triangle) const {
			return slice < p_triangle.slice;
		}
	};

	static_assert(sizeof(Triangle) == 64);

	struct ClusterAABB {
		float min_bounds[3];
		float pad0 = 0.0f;
		float max_bounds[3];
		float pad1 = 0.0f;
	};

	static_assert(sizeof(Vertex) == 32);
	struct BakeDeviceGuard {
		RenderingDevice **device = nullptr;
		RenderingContextDriver **context = nullptr;
		~BakeDeviceGuard();
	};

	Vector<MeshInstance> mesh_instances;

	Vector<Light> lights;
	Vector<LightMetadata> light_metadata;

	struct AreaLightAtlas {
		int mipmap_count;
		Vector2i size;
		PackedByteArray atlas_data;
	} area_light_atlas;

	struct TriangleSort {
		uint32_t cell_index = 0;
		uint32_t triangle_index = 0;
		AABB triangle_aabb;

		bool operator<(const TriangleSort &p_triangle_sort) const {
			return cell_index < p_triangle_sort.cell_index; //sorting by triangle index in this case makes no sense
		}
	};

	template <int T>
	struct TriangleSortAxis {
		bool operator()(const TriangleSort &p_a, const TriangleSort &p_b) const {
			return p_a.triangle_aabb.get_center()[T] < p_b.triangle_aabb.get_center()[T];
		}
	};

	void _plot_triangle_into_triangle_index_list(int p_size, const Vector3i &p_ofs, const AABB &p_bounds, const Vector3 p_points[3], uint32_t p_triangle_index, LocalVector<TriangleSort> &triangles, uint32_t p_grid_size);
	void _sort_triangle_clusters(uint32_t p_cluster_size, uint32_t p_cluster_index, uint32_t p_index_start, uint32_t p_count, LocalVector<TriangleSort> &p_triangle_sort, LocalVector<ClusterAABB> &p_cluster_aabb);

	struct RasterPushConstant {
		float atlas_size[2] = {};
		float uv_offset[2] = {};
		float to_cell_size[3] = {};
		uint32_t base_triangle = 0;
		float to_cell_offset[3] = {};
		float bias = 0.0;
		int32_t grid_size[3] = {};
		uint32_t pad2 = 0;
	};

	struct RasterSeamsPushConstant {
		uint32_t base_index = 0;
		uint32_t slice = 0;
		float uv_offset[2] = {};
		float blend = 0.0;
		uint32_t subslices = 1;
		uint32_t pad = 0;
	};

	struct PushConstant {
		uint32_t atlas_slice = 0;
		uint32_t geometry_slice = 0;
		uint32_t region_ofs[2] = {};
		uint32_t ray_count = 0;
		uint32_t ray_from = 0;
		uint32_t ray_to = 0;
		uint32_t probe_count = 0;
		uint32_t denoiser_range = 0;
		uint32_t material_slice = 0;
		uint32_t output_slice = 0;
		uint32_t ray_pass_size = 0;
	};
	static_assert(sizeof(PushConstant) == 48);

	Vector<Ref<Image>> lightmap_textures;
	LocalVector<uint32_t> emissive_table; // Pairs of (triangle index, CDF as float bits) for emissive NEE.
	double emissive_total_power = 0.0; // Sum of luminance * area over emissive triangles.
	LocalVector<Seam> seams_to_stitch; // Continuous seams, one per pair, kept from geometry setup for stitch_seams().
	Vector<Ref<Image>> shadowmask_textures;
	Vector<Color> probe_values;

	struct DilateParams {
		uint32_t radius;
		uint32_t pad[3];
	};

	struct DenoiseParams {
		float spatial_bandwidth;
		float light_bandwidth;
		float albedo_bandwidth;
		float normal_bandwidth;

		int half_search_window;
		float filter_strength;
		uint32_t slice_count;
		uint32_t pad;
	};

	Error _create_software_acceleration_structure(RenderingDevice *rd, Span<Vertex> vertex_array, Span<Triangle> triangles, const AABB &bounds, int grid_size, uint32_t p_cluster_size, RID &r_triangle_indices_buffer, RID &r_cluster_indices_buffer, RID &r_cluster_aabbs_buffer, RID &grid_texture);
	void _create_raytracing_acceleration_structure(RenderingDevice *p_rd, Span<Triangle> p_triangles, RaytracingResources &r_resources);
	BakeError _blit_meshes_into_atlas(RenderingDevice *p_rd, RID &r_albedo_texture, RID &r_emission_texture, int p_max_texture_size, int p_device_max_texture_size, int p_denoiser_range, bool p_expand_for_oidn, AABB &bounds, Size2i &atlas_size, int &atlas_slices, float p_supersampling_factor, BakeStepFunc p_step_function, void *p_bake_userdata);
	Error _create_acceleration_structures(RenderingDevice *rd, Size2i atlas_size, int atlas_slices, AABB &bounds, int grid_size, uint32_t p_cluster_size, Vector<Probe> &probe_positions, Vector<int> &slice_triangle_count, Vector<int> &slice_seam_count, Vector<Vector<int>> &r_slice_seam_sources, RID &vertex_buffer, RID &triangle_buffer, RID &lights_buffer, RID &r_triangle_indices_buffer, RID &r_cluster_indices_buffer, RID &r_cluster_aabbs_buffer, RID &probe_positions_buffer, RID &grid_texture, RID &seams_buffer, RaytracingResources &r_raytracing, BakeStepFunc p_step_function, void *p_bake_userdata);
	void _raster_geometry_slice(RenderingDevice *rd, Size2i atlas_size, int p_slice, int grid_size, AABB bounds, float p_bias, const Vector<int> &p_slice_triangle_count, RID position_tex, RID unocclude_tex, RID normal_tex, RID mesh_tex, RID raster_depth_buffer, RID rasterize_shader, RID raster_base_uniform);

	BakeError _prepare_oidn_margins(RenderingDevice *p_rd, const Vector<RenderingDevice::Uniform> &p_base_uniforms, RID p_mesh_tex, RID p_normal_tex, RID p_unocclude_tex, const Size2i &p_atlas_size, const Vector<int> &p_slice_seam_count, const Vector<Vector<int>> &p_slice_seam_sources, int p_range, RID p_padded_normal_tex, const std::function<void(int)> &p_prepare_geometry_slice, const std::function<BakeError(int, RID)> &p_process_slice, BakeStepFunc p_step_function, void *p_bake_userdata);
	BakeError _dilate(RenderingDevice *rd, Ref<RDShaderFile> &compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &push_constant, RID &source_light_tex, RID &dest_light_tex, const Size2i &atlas_size, int atlas_slices);
	BakeError _pad_oidn_slice(RenderingDevice *p_rd, Ref<RDShaderFile> &p_compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &p_push_constant, RID p_source_tex, RID p_dest_tex, RID p_margin_tex, RID p_mesh_tex, const Size2i &p_atlas_size, uint32_t p_source_slice, uint32_t p_dest_slice, uint32_t p_geometry_slice, uint32_t p_coefficient_count = 1);
	BakeError _denoise_slice(RenderingDevice *p_rd, Ref<RDShaderFile> &p_compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &p_push_constant, RID p_source_light_tex, RID p_source_normal_tex, RID p_dest_light_tex, RID p_unocclude_tex, float p_denoiser_strength, int p_denoiser_range, const Size2i &p_atlas_size, int p_atlas_slice, int p_material_slice, int p_atlas_slices, bool p_bake_sh, BakeStepFunc p_step_function, void *p_bake_userdata);
	BakeError _pack_l1(RenderingDevice *rd, Ref<RDShaderFile> &compute_shader, const Vector<RenderingDevice::Uniform> &p_base_uniforms, PushConstant &push_constant, RID &source_light_tex, RID &dest_light_tex, const Size2i &atlas_size, int atlas_slices);

	Error _store_pfm(const Vector<uint8_t> &p_data, const Size2i &p_atlas_size, const String &p_name, bool p_shadowmask);
	Ref<Image> _read_pfm(const String &p_name, bool p_shadowmask);
	BakeError _denoise_oidn(const String &p_light_path, const String &p_normal_path, const Size2i &p_atlas_size, int p_atlas_slices, bool p_bake_sh, bool p_shadowmask, const String &p_exe, const String &p_device, BakeStepFunc p_step_function, void *p_bake_userdata, int p_max_memory_mb = 0);

public:
	static RenderingDevice *take_cached_bake_device();
	static void remember_bake_device(RenderingDevice *p_device);
	static void release_bake_device(RenderingDevice *p_device);
	static void clear_bake_cache();

	virtual bool supports_bake_material_func() const override { return true; }
	virtual void add_mesh(const MeshData &p_mesh) override;
	virtual void add_directional_light(const String &p_name, bool p_static, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_angular_distance, float p_shadow_blur) override;
	virtual void add_omni_light(const String &p_name, bool p_static, const Vector3 &p_position, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_range_fade_start, float p_size, float p_shadow_blur, const Basis &p_projector_basis, const Rect2 &p_projector_rect) override;
	virtual void add_spot_light(const String &p_name, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_range_fade_start, float p_spot_angle, float p_spot_inner_angle, float p_spot_attenuation, float p_size, float p_shadow_blur, const Basis &p_projector_basis, const Rect2 &p_projector_rect) override;
	virtual void add_area_light(const String &p_name, bool p_static, const Vector3 &p_position, const Vector3 &p_direction, const Color &p_color, float p_energy, float p_indirect_energy, float p_range, float p_attenuation, float p_range_fade_start, const Vector3 &p_area_width, const Vector3 &p_area_height, float p_size, float p_shadow_blur, const Rect2 &p_texture_rect, float p_max_mipmap) override;
	virtual void add_area_light_atlas(const Vector2i &p_size, int p_mipmap_count, const PackedByteArray &p_atlas_data) override;
	virtual void add_probe(const Vector3 &p_position) override;
	virtual BakeError bake(BakeQuality p_quality, bool p_use_denoiser, float p_denoiser_strength, int p_denoiser_range, int p_bounces, float p_bounce_indirect_energy, float p_bias, bool p_bake_ao, float p_ao_distance, float p_ao_strength, float p_ao_power, float p_ao_contact_distance, float p_ao_contact_strength, int p_ao_samples, int p_max_texture_size, bool p_bake_sh, bool p_bake_shadowmask, bool p_texture_for_bounces, const Ref<Image> &p_environment_panorama, const Basis &p_environment_transform, BakeStepFunc p_step_function = nullptr, void *p_bake_userdata = nullptr, float p_exposure_normalization = 1.0, float p_environment_exposure_multiplier = 1.0, float p_supersampling_factor = 1.0f, bool p_bake_lightmaps = true, float p_indirect_sample_clamp = 0.0f) override;

	void stitch_seams(const Vector<Ref<Image>> &p_slices) override;
	int get_bake_texture_count() const override;
	Ref<Image> get_bake_texture(int p_index) const override;
	int get_shadowmask_texture_count() const override;
	Ref<Image> get_shadowmask_texture(int p_index) const override;
	int get_bake_mesh_count() const override;
	Variant get_bake_mesh_userdata(int p_index) const override;
	Rect2 get_bake_mesh_uv_scale(int p_index) const override;
	int get_bake_mesh_texture_slice(int p_index) const override;
	int get_bake_probe_count() const override;
	Vector3 get_bake_probe_point(int p_probe) const override;
	Vector<Color> get_bake_probe_sh(int p_probe) const override;

	LightmapperRD();
};
