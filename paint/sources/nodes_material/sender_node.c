#include "../global.h"

static ui_node_t *sender_node_create_def() {

	ui_node_t *sender_node_def = ui_node_create(
	    (ui_node_t){.id     = 0,
	                .name   = _tr("Sender Node"),
	                .type   = "SENDER",
	                .x      = 0,
	                .y      = 0,
	                .color  = 0xffa1a1a1,
	                .inputs = any_array_create_from_raw(
	                    (void *[]){
	                        ui_node_socket_create((ui_node_socket_t){.id            = 0,
	                                                                 .node_id       = 0,
	                                                                 .name          = _tr("Value"),
	                                                                 .type          = "VALUE",
	                                                                 .color         = 0xffa1a1a1,
	                                                                 .default_value = f32_array_create_xyz(0.0, 0.0, 0.0),
	                                                                 .min           = 0.0,
	                                                                 .max           = 1.0,
	                                                                 .precision     = 100,
	                                                                 .display       = 0}),
	                    },
	                    1),
	                .outputs = any_array_create_from_raw((void *[]){}, 0),
	                .buttons = any_array_create_from_raw(
	                    (void *[]){
	                        ui_node_button_create((ui_node_button_t){.name          = "Name",
	                                                                 .type          = "TEXT",
	                                                                 .output        = -1,
	                                                                 .default_value = f32_array_create_x(0),
	                                                                 .data          = u8_array_create_from_string("Sender"),
	                                                                 .min           = 0.0,
	                                                                 .max           = 1.0,
	                                                                 .precision     = 100,
	                                                                 .height        = 0}),
	                    },
	                    1),
	                .width = 0,
	                .flags = UI_NODE_FLAG_DOT});

	return sender_node_def;
}

void sender_node_init() {
	any_array_push(nodes_material_utilities, sender_node_create_def());
}

// Brush nodes: the same node, links are resolved before the logic nodes are built (parser_logic_parse)
void sender_node_brush_init() {
	any_array_push(nodes_brush_category0, sender_node_create_def());
}
