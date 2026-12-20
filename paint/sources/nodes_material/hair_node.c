
#include "../global.h"

static char *hair_node_write(ui_node_t *node) {
	char *store = parser_material_store_var_name(node);
	char *key   = string_tmp("%s_hair", store);
	if (string_array_index_of(parser_material_parsed, key) == -1) {
		any_array_push(parser_material_parsed, string_copy(key));

		char *base_col     = parser_material_parse_vector_input(node->inputs->buffer[0]);
		char *melanin_in   = parser_material_parse_value_input(node->inputs->buffer[1], false);
		char *redness_in   = parser_material_parse_value_input(node->inputs->buffer[2], false);
		char *rough_in     = parser_material_parse_value_input(node->inputs->buffer[3], false);
		char *rad_rough_in = parser_material_parse_value_input(node->inputs->buffer[4], false);
		char *coat_in      = parser_material_parse_value_input(node->inputs->buffer[5], false);
		char *shift_in     = parser_material_parse_value_input(node->inputs->buffer[6], false);
		char *rand_col_in  = parser_material_parse_value_input(node->inputs->buffer[7], false);

		// Physical melanin pigment absorption (Chiang 2016 eumelanin + pheomelanin) when Melanin > 0, else direct Color
		parser_material_write(parser_material_kong,
		                      string_tmp("float3 %s_col = clamp(%s, float3(0.002, 0.002, 0.002), float3(1.0, 1.0, 1.0));", store, base_col));
		parser_material_write(parser_material_kong, string_tmp("float %s_mel = clamp(%s, 0.0, 1.0);", store, melanin_in));
		parser_material_write(parser_material_kong,
		                      string_tmp("if (%s_mel > 0.001) { float %s_red = clamp(%s, 0.0, 1.0); float %s_conc = -log(max(1.0 - %s_mel * 0.995, 0.005)); "
		                                 "float3 %s_sig = (%s_conc * (1.0 - %s_red)) * float3(0.419, 0.697, 1.37) + (%s_conc * %s_red) * float3(0.187, 0.400, "
		                                 "1.05); float3 %s_mlin = exp(-%s_sig * 1.6); float3 %s_msrgb = pow(max(%s_mlin, float3(0.0001, 0.0001, 0.0001)), "
		                                 "float3(0.4545, 0.4545, 0.4545)); %s_col = lerp(%s_col, %s_msrgb, clamp(%s_mel * 10.0, 0.0, 1.0)); }",
		                                 store, store, redness_in, store, store, store, store, store, store, store, store, store, store, store, store, store,
		                                 store, store));

		// Pack hair BSDF parameters into standard PBR channels for the full path tracer:
		// Occlusion = Radial Roughness, Roughness = Longitudinal Roughness, Metallic = Coat, Normal = (Shift, Random Color, 0.15 marker)
		parser_material_write(parser_material_kong, string_tmp("float %s_occ = clamp(%s, 0.05, 1.0);", store, rad_rough_in));
		parser_material_write(parser_material_kong, string_tmp("float %s_rough = clamp(%s, 0.05, 1.0);", store, rough_in));
		parser_material_write(parser_material_kong, string_tmp("float %s_met = clamp(%s, 0.0, 1.0);", store, coat_in));
		parser_material_write(parser_material_kong,
		                      string_tmp("float3 %s_nor = float3(clamp(%s, 0.0, 1.0), clamp(%s, 0.0, 1.0), 0.15);", store, shift_in, rand_col_in));
	}
	return store;
}

char *hair_node_vector(ui_node_t *node, ui_node_socket_t *socket) {
	char *store = hair_node_write(node);
	if (socket == node->outputs->buffer[4]) {
		return string_tmp("%s_nor", store);
	}
	return string_tmp("%s_col", store);
}

char *hair_node_value(ui_node_t *node, ui_node_socket_t *socket) {
	char *store = hair_node_write(node);
	if (socket == node->outputs->buffer[1]) {
		return string_tmp("%s_occ", store);
	}
	if (socket == node->outputs->buffer[2]) {
		return string_tmp("%s_rough", store);
	}
	return string_tmp("%s_met", store);
}

void hair_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_material_texture, _tr("Hair"), "HAIR", 0xff4982a0, NULL);

	any_array_push(n->inputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Color"),
	                                                                   .type          = "RGBA",
	                                                                   .color         = 0xffc7c729,
	                                                                   .default_value = f32_array_create_xyzw(0.48, 0.20, 0.12, 1.0),
	                                                                   .min           = 0.0,
	                                                                   .max           = 1.0,
	                                                                   .precision     = 100,
	                                                                   .display       = 0}));
	nodes_mesh_def_value(n, _tr("Melanin"), 0.0, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Melanin Redness"), 0.5, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Roughness"), 0.28, 0.05, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Radial Roughness"), 0.38, 0.05, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Coat"), 0.45, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Shift"), 0.28, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Random Color"), 0.25, 0.0, 1.0, 100);

	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Base Color"),
	                                                                    .type          = "RGBA",
	                                                                    .color         = 0xffc7c729,
	                                                                    .default_value = f32_array_create_xyzw(0.48, 0.20, 0.12, 1.0),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Occlusion"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.38),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Roughness"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.28),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Metallic"),
	                                                                    .type          = "VALUE",
	                                                                    .color         = 0xffa1a1a1,
	                                                                    .default_value = f32_array_create_x(0.45),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));
	any_array_push(n->outputs, ui_node_socket_create((ui_node_socket_t){.name          = _tr("Normal"),
	                                                                    .type          = "VECTOR",
	                                                                    .color         = 0xff6363c7,
	                                                                    .default_value = f32_array_create_xyz(0.28, 0.25, 0.15),
	                                                                    .min           = 0.0,
	                                                                    .max           = 1.0,
	                                                                    .precision     = 100}));

	any_map_set(parser_material_node_vectors, "HAIR", hair_node_vector);
	any_map_set(parser_material_node_values, "HAIR", hair_node_value);
}
