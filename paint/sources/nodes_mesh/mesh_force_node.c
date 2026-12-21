#include "../global.h"

mesh_geo_t *mesh_force_node_eval(ui_node_t *node) {
	return nodes_mesh_eval_input(node, 0);
}

void mesh_force_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_mesh_modifier, _tr("Force"), "MESH_FORCE", 0xff4982a0, "MESH");
	nodes_mesh_def_mesh(n);
	nodes_mesh_def_vector(n, _tr("Vector"), 0.0, 0.0, 0.0, -50.0, 50.0);
	nodes_mesh_def_value(n, _tr("Start Frame"), 0, 0, 250, 1);
	nodes_mesh_def_value(n, _tr("Frames"), 1, 0, 250, 1);
	nodes_mesh_def_button(n, _tr("Mode"), "ENUM", 0, "Impulse\nForce");
	any_map_set(nodes_mesh_node_evals, "MESH_FORCE", mesh_force_node_eval);
}
