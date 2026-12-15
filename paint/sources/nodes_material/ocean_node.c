
#include "../global.h"

static char *str_ocean_noise = "\
float ocean_hash21(float2 p) { \
	float3 p3 = frac(float3(p.x, p.y, p.x) * 0.1031); \
	p3 = p3 + dot(p3, float3(p3.y, p3.z, p3.x) + 33.33); \
	return frac((p3.x + p3.y) * p3.z); \
} \
float2 ocean_hash22(float2 p) { \
	return float2(ocean_hash21(p), ocean_hash21(p + float2(127.1, 311.7))); \
} \
float ocean_vnoise(float2 p) { \
	float2 i = floor(p); \
	float2 f = frac(p); \
	float2 u = f * f * (3.0 - 2.0 * f); \
	float a = ocean_hash21(i); \
	float b = ocean_hash21(i + float2(1.0, 0.0)); \
	float c = ocean_hash21(i + float2(0.0, 1.0)); \
	float d = ocean_hash21(i + float2(1.0, 1.0)); \
	return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y); \
} \
float2 ocean_vnoise_grad(float2 p) { \
	float2 i = floor(p); \
	float2 f = frac(p); \
	float2 u = f * f * (3.0 - 2.0 * f); \
	float2 du = 6.0 * f * (1.0 - f); \
	float a = ocean_hash21(i); \
	float b = ocean_hash21(i + float2(1.0, 0.0)); \
	float c = ocean_hash21(i + float2(0.0, 1.0)); \
	float d = ocean_hash21(i + float2(1.0, 1.0)); \
	float k = a - b - c + d; \
	return float2(((b - a) + k * u.y) * du.x, ((c - a) + k * u.x) * du.y); \
} \
float4 ocean_sphere_layer(float2 p, float r_min, float r_max, float spawn_th, float world_scale) { \
	float2 n = floor(p); \
	float2 f = frac(p); \
	float best_h = 0.0; \
	float2 best_n = float2(0.0, 0.0); \
	float best_id = 0.0; \
	for (int j = -1; j <= 1; j += 1) { \
		for (int i = -1; i <= 1; i += 1) { \
			float2 g = float2(float(i), float(j)); \
			float2 cell = n + g; \
			float id = ocean_hash21(cell + float2(43.17, 19.83)); \
			if (id > spawn_th) { \
				float2 o = ocean_hash22(cell) * 0.58 + float2(0.21, 0.21); \
				float rad = lerp(r_min, r_max, ocean_hash21(cell + float2(91.7, 13.4))); \
				float2 dv = f - (g + o); \
				float d2 = dot(dv, dv); \
				float r2 = rad * rad; \
				if (d2 < r2) { \
					float h = rad * world_scale * sqrt(max(1.0 - d2 / r2, 0.0)); \
					if (h > best_h) { \
						best_h = h; \
						best_n = dv / rad; \
						best_id = id; \
					} \
				} \
			} \
		} \
	} \
	return float4(best_h, best_n.x, best_n.y, best_id); \
} \
float ocean_voronoi_edge(float2 p) { \
	float2 n = floor(p); \
	float2 f = frac(p); \
	float md1 = 8.0; \
	float md2 = 8.0; \
	for (int j = -1; j <= 1; j += 1) { \
		for (int i = -1; i <= 1; i += 1) { \
			float2 g = float2(float(i), float(j)); \
			float2 r = g + ocean_hash22(n + g) * 0.78 + float2(0.11, 0.11) - f; \
			float d = dot(r, r); \
			if (d < md1) { \
				md2 = md1; \
				md1 = d; \
			} \
			else if (d < md2) { \
				md2 = d; \
			} \
		} \
	} \
	return sqrt(md2) - sqrt(md1); \
} \
float3 ocean_voronoi_cell(float2 p) { \
	float2 n = floor(p); \
	float2 f = frac(p); \
	float md1 = 8.0; \
	float md2 = 8.0; \
	float cid = 0.0; \
	for (int j = -1; j <= 1; j += 1) { \
		for (int i = -1; i <= 1; i += 1) { \
			float2 g = float2(float(i), float(j)); \
			float2 cell = n + g; \
			float2 r = g + ocean_hash22(cell) * 0.80 + float2(0.10, 0.10) - f; \
			float d = dot(r, r); \
			if (d < md1) { \
				md2 = md1; \
				md1 = d; \
				cid = ocean_hash21(cell + float2(57.3, 19.1)); \
			} \
			else if (d < md2) { \
				md2 = d; \
			} \
		} \
	} \
	float r1 = sqrt(md1); \
	return float3(r1, sqrt(md2) - r1, cid); \
} \
float ocean_fbm(float2 p) { \
	float v = 0.0; \
	float a = 0.5; \
	for (int k = 0; k < 4; k += 1) { \
		v += ocean_vnoise(p) * a; \
		p = float2(p.x * 0.80 - p.y * 0.60, p.x * 0.60 + p.y * 0.80) * 2.04 + float2(13.7, 7.9); \
		a *= 0.5; \
	} \
	return v; \
} \
float2 ocean_fbm_grad(float2 p) { \
	float2 g = ocean_vnoise_grad(p) * 0.55; \
	float2 p1 = float2(p.x * 0.80 - p.y * 0.60, p.x * 0.60 + p.y * 0.80) * 2.05 + float2(13.7, 7.9); \
	float2 g1 = ocean_vnoise_grad(p1) * 0.30; \
	g += float2(g1.x * 0.80 + g1.y * 0.60, -g1.x * 0.60 + g1.y * 0.80); \
	float2 p2 = float2(p1.x * 0.80 - p1.y * 0.60, p1.x * 0.60 + p1.y * 0.80) * 2.05 + float2(29.3, 17.1); \
	float2 g2 = ocean_vnoise_grad(p2) * 0.15; \
	g += float2(g2.x * 0.28 + g2.y * 0.96, -g2.x * 0.96 + g2.y * 0.28); \
	return g; \
} \
struct ocean_foam_res {\n\
	float foam;\n\
	float bao;\n\
	float frough;\n\
	float dome;\n\
	float is_hollow;\n\
	float2 nor_xy;\n\
};\n\
ocean_foam_res ocean_foam_eval(float2 fp, float raw_foam, float t) { \
	ocean_foam_res res; \
	res.foam = 0.0; \
	res.bao = 1.0; \
	res.frough = 0.02; \
	res.dome = 0.0; \
	res.is_hollow = 0.0; \
	res.nor_xy = float2(0.0, 0.0); \
	if (raw_foam < 0.012) { \
		return res; \
	} \
	float2 drift = float2(t * 0.032, -t * 0.042); \
	float2 w1 = float2(ocean_vnoise(fp * 0.85 + drift + float2(3.1, 7.4)), ocean_vnoise(fp * 0.85 + drift + float2(19.2, 11.8))); \
	float2 w2 = float2(ocean_vnoise(fp * 2.5 - drift * 0.6 + float2(8.3, 21.6)), ocean_vnoise(fp * 2.5 - drift * 0.6 + float2(37.4, 5.9))); \
	float2 w3 = float2(ocean_vnoise(fp * 7.2 + drift * 0.4 + float2(14.7, 3.2)), ocean_vnoise(fp * 7.2 + drift * 0.4 + float2(29.1, 41.5))); \
	float2 q  = fp + (w1 - float2(0.5, 0.5)) * 0.34 + (w2 - float2(0.5, 0.5)) * 0.10 + (w3 - float2(0.5, 0.5)) * 0.028; \
	float pocket  = ocean_vnoise(fp * 0.56 + drift * 0.28 + float2(11.2, 4.7)); \
	float lobe    = ocean_vnoise(fp * 1.75 + drift * 0.55 + float2(27.5, 13.3)); \
	float tongue  = ocean_vnoise(q * 2.85 - drift * 0.42 + float2(5.9, 31.1)); \
	float froth_n = ocean_fbm(q * 7.8 + drift * 0.32); \
	float fine_n  = ocean_fbm(q * 22.0 - drift * 0.25 + float2(43.2, 11.7)); \
	float pocket_boost = smoothstep(0.42, 0.80, pocket) * 0.66 * smoothstep(0.10, 0.48, raw_foam); \
	float eff = clamp(raw_foam + pocket_boost + (lobe - 0.5) * 0.30 * smoothstep(0.05, 0.42, raw_foam) + (tongue - 0.5) * 0.22 * smoothstep(0.06, 0.50, raw_foam) + (froth_n - 0.5) * 0.16 * smoothstep(0.03, 0.34, raw_foam), 0.0, 1.68); \
	if (eff <= 0.038) { \
		return res; \
	} \
	float lip_core = smoothstep(0.52, 0.94, eff); \
	float cluster  = smoothstep(0.30, 0.72, pocket * 0.52 + lobe * 0.48); \
	float3 vc1 = ocean_voronoi_cell(q * 10.5); \
	float3 vc2 = ocean_voronoi_cell(q * 21.0 + float2(17.3, 9.1)); \
	float3 vc3 = ocean_voronoi_cell(q * 44.0 + float2(41.2, 27.6)); \
	float3 mf0 = ocean_voronoi_cell(q * 62.0 + float2(23.8, 14.2)); \
	float3 mf1 = ocean_voronoi_cell(q * 112.0 + float2(7.1, 51.3)); \
	float3 mf2 = ocean_voronoi_cell(q * 215.0 + float2(63.4, 19.8)); \
	float pillow = ocean_fbm(q * 5.2 + float2(4.3, 12.1)); \
	float2 pil_g = ocean_fbm_grad(q * 5.2 + float2(4.3, 12.1)); \
	float2 fine_g = ocean_fbm_grad(q * 20.0 + float2(19.4, 7.2)); \
	float2 micro_g = ocean_vnoise_grad(q * 64.0 + float2(31.7, 8.9)); \
	float2 gran_g = ocean_vnoise_grad(q * 135.0 + float2(11.3, 47.2)); \
	float lace_mod = 0.68 + 0.64 * fine_n; \
	float w1_thick = lerp(0.036, 0.26, smoothstep(0.12, 0.78, eff)) * lace_mod; \
	float w2_thick = lerp(0.042, 0.30, smoothstep(0.10, 0.74, eff)) * lace_mod; \
	float w3_thick = lerp(0.052, 0.34, smoothstep(0.16, 0.70, eff)) * lace_mod; \
	float web1 = 1.0 - smoothstep(w1_thick * 0.25, w1_thick, vc1.y); \
	float web2 = 1.0 - smoothstep(w2_thick * 0.25, w2_thick, vc2.y); \
	float web3 = 1.0 - smoothstep(w3_thick * 0.24, w3_thick, vc3.y); \
	float lace_net = max(web1, max(web2 * 0.90, web3 * 0.72)); \
	float dense_sheet = smoothstep(0.38, 0.68, eff + (pillow - 0.5) * 0.28 + (froth_n - 0.5) * 0.18 + (fine_n - 0.5) * 0.10); \
	float hole_allow = (1.0 - lip_core * 0.80) * (0.28 + 0.72 * cluster); \
	float hole1 = (1.0 - smoothstep(0.08, 0.22, vc1.x)) * smoothstep(0.60, 0.90, vc1.z) * hole_allow * 0.85; \
	float hole2 = (1.0 - smoothstep(0.07, 0.20, vc2.x)) * smoothstep(0.56, 0.90, vc2.z) * hole_allow * 0.65; \
	float lip_pin = (1.0 - smoothstep(0.06, 0.18, mf0.x)) * smoothstep(0.68, 0.95, mf0.z) * 0.38; \
	float eyelets = clamp(max(max(hole1, hole2), lip_pin * (0.45 + 0.55 * cluster)), 0.0, 0.88); \
	float dense_body = clamp(dense_sheet * (1.0 - eyelets * 0.88), 0.0, 1.0); \
	float wisp_env = smoothstep(0.14, 0.66, tongue * 0.48 + pocket * 0.34 + froth_n * 0.18); \
	float lace_body = lace_net * smoothstep(0.08, 0.44, eff) * lerp(wisp_env, 1.0, smoothstep(0.28, 0.62, eff)); \
	float milky_plume = smoothstep(0.04, 0.46, eff) * smoothstep(0.24, 0.76, froth_n * 0.50 + tongue * 0.32 + pocket * 0.18) * (0.22 + 0.28 * fine_n); \
	float micro_froth = (1.0 - smoothstep(0.03, 0.22, mf0.y)) * 0.32 + (1.0 - smoothstep(0.04, 0.24, mf1.y)) * 0.36 + (1.0 - smoothstep(0.05, 0.26, mf2.y)) * 0.28; \
	float micro_dimple = smoothstep(0.22, 0.04, mf0.x) * 0.26 + smoothstep(0.20, 0.03, mf1.x) * 0.34 + smoothstep(0.22, 0.04, mf2.x) * 0.24; \
	float micro_pore = smoothstep(0.13, 0.02, mf1.x) * smoothstep(0.58, 0.94, mf1.z) * 0.20 + smoothstep(0.15, 0.03, mf2.x) * smoothstep(0.55, 0.94, mf2.z) * 0.16; \
	float base_vis = clamp(max(dense_body, max(lace_body * 0.90, milky_plume)), 0.0, 1.0); \
	base_vis = clamp(base_vis * (1.0 - micro_pore * (1.0 - lip_core * 0.55)), 0.0, 1.0); \
	float pil_shade = clamp(dot(normalize(float3(pil_g.x * 0.70 + fine_g.x * 0.35, pil_g.y * 0.70 + fine_g.y * 0.35, 1.0)), normalize(float3(-0.48, 0.62, 1.25))), 0.0, 1.0); \
	float base_ao = clamp(0.68 + 0.18 * pillow + 0.18 * pil_shade + 0.08 * fine_n + 0.08 * micro_froth - 0.24 * micro_dimple - 0.14 * eyelets * dense_sheet + 0.06 * lip_core, 0.56, 1.08); \
	float base_rough = lerp(0.60, 0.38, clamp(lip_core * 0.40 + micro_froth * 0.55, 0.0, 1.0)); \
	float2 base_nor = (pil_g * 0.46 + fine_g * 0.34 + micro_g * 0.22 + gran_g * 0.16) * (0.45 + 0.55 * dense_body) + float2(mf1.y - 0.24, mf2.y - 0.24) * 0.24; \
	float2 sp = fp + drift * 0.45; \
	float best_h = 0.0; \
	float2 best_n = float2(0.0, 0.0); \
	float bub_zone = smoothstep(0.09, 0.36, eff) * (1.0 - lip_core * 0.78); \
	if (bub_zone > 0.04) { \
		float cl_bias = lerp(0.16, 0.0, cluster); \
		float4 b1 = ocean_sphere_layer(sp * 16.5, 0.23, 0.43, clamp(lerp(0.84, 0.58, bub_zone) + cl_bias, 0.0, 0.96), 1.0 / 16.5); \
		float4 b2 = ocean_sphere_layer(sp * 28.0 + float2(17.3, 9.1), 0.24, 0.44, clamp(lerp(0.80, 0.48, bub_zone) + cl_bias, 0.0, 0.96), 1.0 / 28.0); \
		float4 b3 = ocean_sphere_layer(sp * 46.0 + float2(41.7, 23.8), 0.25, 0.45, clamp(lerp(0.78, 0.46, smoothstep(0.10, 0.52, eff)) + cl_bias, 0.0, 0.96), 1.0 / 46.0); \
		float pocket_ok = smoothstep(0.28, 0.64, tongue * 0.48 + lobe * 0.52 + smoothstep(0.26, 0.58, eff) * 0.28); \
		if (b3.x > best_h && pocket_ok > 0.34 && lip_core < 0.72) { best_h = b3.x; best_n = b3.yz; } \
		if (b2.x > best_h && pocket_ok > 0.30 && lip_core < 0.62) { best_h = b2.x; best_n = b2.yz; } \
		if (b1.x > best_h && pocket_ok > 0.38 && lip_core < 0.44) { best_h = b1.x; best_n = b1.yz; } \
	} \
	float foam_vis = base_vis; \
	float out_ao = base_ao; \
	float out_rough = base_rough; \
	float out_dome = smoothstep(0.05, 0.48, base_vis) * 0.72; \
	float out_hollow = 0.0; \
	float2 out_nor = base_nor; \
	if (best_h > 0.0) { \
		float u2 = min(best_n.x * best_n.x + best_n.y * best_n.y, 0.995); \
		float u  = sqrt(u2); \
		float zu = sqrt(max(1.0 - u2, 0.0)); \
		float edge_aa = smoothstep(1.0, 0.90, u); \
		float3 sn = normalize(float3(best_n.x, best_n.y, max(zu, 0.14))); \
		float spec1 = pow(max(dot(sn, normalize(float3(-0.48, 0.62, 1.62))), 0.0), 115.0); \
		float spec2 = pow(max(dot(sn, normalize(float3(0.42, -0.54, 0.85))), 0.0), 38.0) * 0.28; \
		float film = clamp(0.03 + 0.84 * pow(1.0 - zu, 1.55), 0.0, 1.0); \
		float rim_ring = smoothstep(0.75, 0.94, u) * 0.46; \
		float bub_foam = clamp(film + rim_ring + spec1 * 0.95 + spec2, 0.0, 1.0) * edge_aa; \
		float bub_ao = clamp(0.76 + 0.24 * pow(zu, 0.45) + rim_ring * 0.20 + spec1 * 0.38, 0.68, 1.12); \
		float bub_rough = lerp(0.016, 0.072, film); \
		float clear_win = smoothstep(0.86, 0.50, u) * edge_aa; \
		float collar = exp(-pow((u - 0.91) / 0.12, 2.0)) * base_vis * 0.45; \
		float carved_base = clamp(base_vis * (1.0 - clear_win * 0.92) + collar, 0.0, 1.0); \
		foam_vis = max(carved_base, bub_foam); \
		out_ao = lerp(out_ao, bub_ao, edge_aa * (0.45 + 0.55 * clear_win)); \
		out_rough = lerp(out_rough, bub_rough, edge_aa); \
		out_dome = max(out_dome, edge_aa); \
		out_hollow = edge_aa * clear_win; \
		out_nor = lerp(out_nor, best_n, edge_aa); \
	} \
	float foam_mapped = 0.0; \
	if (foam_vis > 0.002) { \
		foam_mapped = clamp(lerp(0.30, 1.0, pow(foam_vis, 0.58)) * smoothstep(0.002, 0.055, foam_vis), 0.0, 1.0); \
	} \
	res.foam = foam_mapped; \
	res.bao = out_ao; \
	res.frough = out_rough; \
	res.dome = out_dome; \
	res.is_hollow = out_hollow; \
	res.nor_xy = out_nor; \
	return res; \
} \
float2 ocean_capillary_grad(float2 p, float t) { \
	float2 g0 = ocean_vnoise_grad(float2(p.x * 0.92 + p.y * 0.38, -p.x * 0.38 + p.y * 0.92) * 1.35 + float2(t * 0.32, t * 0.18)); \
	float2 g1 = ocean_vnoise_grad(float2(p.x * 0.72 - p.y * 0.69,  p.x * 0.69 + p.y * 0.72) * 2.45 + float2(-t * 0.26, t * 0.34)); \
	float2 g2 = ocean_vnoise_grad(float2(p.x * 0.28 + p.y * 0.96, -p.x * 0.96 + p.y * 0.28) * 4.20 + float2(t * 0.42, -t * 0.29)); \
	float2 g3 = ocean_vnoise_grad(float2(p.x * 0.85 - p.y * 0.52,  p.x * 0.52 + p.y * 0.85) * 7.80 + float2(-t * 0.55, -t * 0.38)); \
	return g0 * 0.40 + g1 * 0.30 + g2 * 0.19 + g3 * 0.11; \
} \
";

static char *ocean_node_write(ui_node_t *node) {
	char *store = parser_material_store_var_name(node);
	char *key   = string_tmp("%s_ocean", store);
	if (string_array_index_of(parser_material_parsed, key) == -1) {
		any_array_push(parser_material_parsed, string_copy(key));
		node_shader_add_function(parser_material_kong, str_ocean_noise);
		node_shader_add_texture(parser_material_kong, "texocean_shade", "_texocean_shade");
		node_shader_add_constant(parser_material_kong, "float2 texocean_shade_size", "_size(_texocean_shade)");
		node_shader_add_constant(parser_material_kong, "float ocean_frame", "_timeline_frame");

		char *water_col    = parser_material_parse_vector_input(node->inputs->buffer[0]);
		char *foam_col     = parser_material_parse_vector_input(node->inputs->buffer[1]);
		char *rough_in     = parser_material_parse_value_input(node->inputs->buffer[2], false);
		char *clarity_in   = parser_material_parse_value_input(node->inputs->buffer[3], false);
		char *foam_mult    = parser_material_parse_value_input(node->inputs->buffer[4], false);
		char *detail_str   = parser_material_parse_value_input(node->inputs->buffer[5], false);
		char *detail_scale = parser_material_parse_value_input(node->inputs->buffer[6], false);

		char *uv_src = parser_material_atlas_uv ? "tex_coord_atlas" : "tex_coord";
		parser_material_write(parser_material_kong, string_tmp("float2 %s_uv = float2(frac(%s.x), 1.0 - frac(%s.y));", store, uv_src, uv_src));
		parser_material_write(parser_material_kong, string_tmp("float2 %s_half = float2(0.5, 0.5) / max(constants.texocean_shade_size, float2(1.0, 1.0));", store));
		parser_material_write(parser_material_kong, string_tmp("float2 %s_suv = clamp(%s_uv, %s_half, float2(1.0, 1.0) - %s_half);", store, store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float4 %s_s = float4(0.5, 0.5, 0.0, 0.5);", store));
		parser_material_write(parser_material_kong, string_tmp("if (constants.texocean_shade_size.x > 1.5) { %s_s = sample_lod(texocean_shade, sampler_linear, %s_suv, 0.0); }", store, store));

		// Dense creamy micro-froth seafoam + lacy cellular webbing + hollow glassy soap bubbles
		parser_material_write(parser_material_kong, string_tmp("float %s_t = constants.ocean_frame / 24.0;", store));
		parser_material_write(parser_material_kong, string_tmp("float %s_dscale = max(%s, 0.5);", store, detail_scale));
		parser_material_write(parser_material_kong, string_tmp("float2 %s_fp = %s_uv * (%s_dscale * 0.58);", store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_raw_foam = clamp(%s_s.b * (%s), 0.0, 1.8);", store, store, foam_mult));
		parser_material_write(parser_material_kong, string_tmp("ocean_foam_res %s_fe = ocean_foam_eval(%s_fp, %s_raw_foam, %s_t);", store, store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_foam = %s_fe.foam;", store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_bao = %s_fe.bao;", store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_frough = %s_fe.frough;", store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_dome = %s_fe.dome;", store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_is_hollow = %s_fe.is_hollow;", store, store));

		// Water transmittance tint: crystal-clear tropical turquoise, fading invisibly (ior->1.0) right ahead of shoreline foam
		parser_material_write(parser_material_kong, string_tmp("float %s_wvis = smoothstep(0.02, 0.24, %s_s.a);", store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_crest = smoothstep(0.42, 0.82, %s_s.a);", store, store));
		parser_material_write(parser_material_kong, string_tmp("float3 %s_deep = (%s) * float3(0.84, 0.96, 1.0);", store, water_col));
		parser_material_write(parser_material_kong, string_tmp("float3 %s_shallow = min((%s) * float3(1.06, 1.10, 1.06), float3(1.0, 1.0, 1.0));", store, water_col));
		parser_material_write(parser_material_kong, string_tmp("float3 %s_wcol = lerp(float3(1.0, 1.0, 1.0), lerp(%s_deep, %s_shallow, %s_crest), %s_wvis);", store, store, store, store, store));
		// Luminous creamy snow-white foam with soft pearly cool-white pillow & micro-froth depth (no dark marble outlines)
		parser_material_write(parser_material_kong, string_tmp("float3 %s_fshaded = clamp((%s) * lerp(float3(0.72, 0.76, 0.81), float3(1.05, 1.05, 1.04), clamp((%s_bao - 0.56) / 0.50, 0.0, 1.0)), float3(0.0, 0.0, 0.0), float3(1.0, 1.0, 1.0));", store, foam_col, store));
		parser_material_write(parser_material_kong, string_tmp("float3 %s_col = lerp(%s_wcol, %s_fshaded, %s_foam);", store, store, store, store));

		// Occlusion controls volume clarity: invisible ahead of foam (1.0), crystal clear water between bubbles, 0.0 on dense foam
		parser_material_write(parser_material_kong, string_tmp("float %s_base_occ = lerp(1.0, clamp(%s, 0.0, 1.0), %s_wvis);", store, clarity_in, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_occ = lerp(%s_base_occ, 0.0, %s_foam);", store, store, store));

		// Roughness: glassy water -> mirror-glossy hollow soap-bubble domes (0.02) & velvety-wet dense micro-froth (0.36..0.54)
		parser_material_write(parser_material_kong, string_tmp("float %s_rough = lerp(clamp(%s, 0.005, 1.0), %s_frough, max(%s_foam, %s_dome));", store, rough_in, store, store, store));
		// Metallic encodes IOR = 1.0 + metallic (0.0 invisible air -> 1.333 water -> 1.48 double-film glassy soap bubble -> 0.0 opaque foam)
		parser_material_write(parser_material_kong, string_tmp("float %s_wior = lerp(0.333, 0.48, %s_is_hollow) * max(%s_wvis, %s_is_hollow);", store, store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_met = lerp(%s_wior, 0.0, %s_foam);", store, store, store));
		// Keep entire surface in the continuous dielectric/subsurface medium path so foam & bubbles blend cleanly
		parser_material_write(parser_material_kong, string_tmp("float %s_subs = 1.0;", store));

		// High-res FFT residual detail normal + analytical capillary wave ripples + pillowy froth / 3D bubble normals
		parser_material_write(parser_material_kong, string_tmp("float3 %s_wnor = float3(0.0, 0.0, 1.0);", store));
		parser_material_write(parser_material_kong, string_tmp("if (%s_dome < 0.99) { float2 %s_nxy = (%s_s.rg * 2.0 - float2(1.0, 1.0)) * (%s * 1.35); float2 %s_cap = ocean_capillary_grad(%s_uv * (%s_dscale * 1.05), %s_t) * (0.26 * (%s)); float2 %s_dith = float2(ocean_hash21(%s_uv * 2048.0) - 0.5, ocean_hash21(%s_uv * 2048.0 + float2(71.3, 19.7)) - 0.5) * 0.0025; %s_wnor = normalize(float3(%s_nxy.x - %s_cap.x + %s_dith.x, %s_nxy.y - %s_cap.y + %s_dith.y, 1.0)); }", store, store, store, detail_str, store, store, store, store, detail_str, store, store, store, store, store, store, store, store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float2 %s_fn = %s_fe.nor_xy;", store, store));
		parser_material_write(parser_material_kong, string_tmp("float %s_spz = sqrt(max(1.0 - min(%s_fn.x * %s_fn.x + %s_fn.y * %s_fn.y, 0.99), 0.0));", store, store, store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float3 %s_snor = normalize(float3(%s_fn.x, %s_fn.y, max(%s_spz, 0.14)));", store, store, store, store));
		parser_material_write(parser_material_kong, string_tmp("float3 %s_nor = normalize(lerp(%s_wnor, %s_snor, %s_dome)) * 0.5 + float3(0.5, 0.5, 0.5);", store, store, store, store));
	}
	return store;
}

char *ocean_node_vector(ui_node_t *node, ui_node_socket_t *socket) {
	char *store = ocean_node_write(node);
	if (socket == node->outputs->buffer[4]) {
		return string_tmp("%s_nor", store);
	}
	return string_tmp("%s_col", store);
}

char *ocean_node_value(ui_node_t *node, ui_node_socket_t *socket) {
	char *store = ocean_node_write(node);
	if (socket == node->outputs->buffer[1]) {
		return string_tmp("%s_occ", store);
	}
	if (socket == node->outputs->buffer[2]) {
		return string_tmp("%s_rough", store);
	}
	if (socket == node->outputs->buffer[3]) {
		return string_tmp("%s_met", store);
	}
	if (socket == node->outputs->buffer[5]) {
		return string_tmp("%s_subs", store);
	}
	if (socket == node->outputs->buffer[6]) {
		return string_tmp("%s_foam", store);
	}
	return string_tmp("%s_s.a", store);
}

void ocean_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_material_texture, _tr("Ocean"), "OCEAN", 0xff4982a0, NULL);

	any_array_push(n->inputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Water Color"),
	                                                                   .type          = "RGBA",
	                                                                   .color         = 0xffc7c729,
	                                                                   .default_value = f32_array_create_xyzw(0.18, 0.62, 0.76, 1.0),
	                                                                   .min           = 0.0,
	                                                                   .max           = 1.0,
	                                                                   .precision     = 100,
	                                                                   .display       = 0}));
	any_array_push(n->inputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Foam Color"),
	                                                                   .type          = "RGBA",
	                                                                   .color         = 0xffc7c729,
	                                                                   .default_value = f32_array_create_xyzw(0.94, 0.96, 0.98, 1.0),
	                                                                   .min           = 0.0,
	                                                                   .max           = 1.0,
	                                                                   .precision     = 100,
	                                                                   .display       = 0}));
	nodes_mesh_def_value(n, _tr("Roughness"), 0.025, 0.0, 0.5, 1000);
	nodes_mesh_def_value(n, _tr("Clarity"), 0.78, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Foam"), 1.0, 0.0, 3.0, 100);
	nodes_mesh_def_value(n, _tr("Detail"), 1.0, 0.0, 4.0, 100);
	nodes_mesh_def_value(n, _tr("Detail Scale"), 12.0, 1.0, 64.0, 10);

	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Base Color"),
	                                                                    .type          = "RGBA",
	                                                                    .color         = 0xffc7c729,
	                                                                    .default_value = f32_array_create_xyzw(0.18, 0.62, 0.76, 1.0),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Occlusion"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.78),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Roughness"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.025),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Metallic"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.333),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Normal"),
	                                                                    .type          = "VECTOR",
	                                                                    .color         = 0xff6363c7,
	                                                                    .default_value = f32_array_create_xyz(0.5, 0.5, 1.0),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Subsurface"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(1.0),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Foam"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.0),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Crest"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.5),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));

	any_map_set(parser_material_node_vectors, "OCEAN", ocean_node_vector);
	any_map_set(parser_material_node_values, "OCEAN", ocean_node_value);
}
