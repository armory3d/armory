#include "iron_ui.h"

#include "iron_draw.h"
#include "iron_gpu.h"
#include "iron_string.h"
#include "iron_system.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int    ui_dot_click_id      = -1;
static double ui_dot_click_time    = 0.0;
static bool   ui_dot_label_pressed = false;
static int    ui_dot_edit_id       = -1;
static bool   ui_dot_edit_pending  = false;
static char  *ui_dot_edit_text     = NULL;
static char  *ui_dot_edit_original = NULL;

float UI_DOT_SIZE() {
	return UI_LINE_H() * 0.7;
}

// Clear of the selection ring: ring (half the icon + 6), socket radius (6), gap (2)
float UI_DOT_STEM() {
	return UI_DOT_SIZE() / 2.0 + 14.0 * UI_NODES_SCALE();
}

void ui_dot_begin_frame(ui_node_canvas_t *canvas) {
	ui_dot_label_pressed = false;
	if (ui_dot_edit_id != -1 && ui_get_node(canvas->nodes, ui_dot_edit_id) == NULL) {
		ui_dot_edit_id = -1;
		ui_deselect_text(ui_get_current());
	}
}

bool ui_dot_label_was_pressed() {
	return ui_dot_label_pressed;
}

static char *ui_dot_label(ui_node_t *node) {
	char *text = ui_nodes_on_dot_label != NULL ? ui_nodes_on_dot_label(node) : NULL;
	return text != NULL ? text : node->name;
}

static float ui_dot_ring_radius() {
	return UI_DOT_SIZE() / 2.0 + ui_p(6);
}

void ui_node_dot_center(ui_node_t *node, float *x, float *y) {
	*x = node->outputs->length > 0 ? UI_NODE_X(node) + UI_DOT_SIZE() / 2.0 : UI_NODE_X(node) + UI_NODE_W(node) - UI_DOT_SIZE() / 2.0;
	*y = UI_NODE_Y(node) + UI_NODE_H(NULL, node) / 2.0;
}

bool ui_dot_hit(ui_node_t *node) {
	ui_t *current = ui_get_current();
	float cx;
	float cy;
	ui_node_dot_center(node, &cx, &cy);
	float dx = current->input_x - current->_window_x - cx;
	float dy = current->input_y - current->_window_y - cy;
	float r  = ui_dot_ring_radius();
	return dx * dx + dy * dy <= r * r;
}

ui_node_t *ui_node_at_input(ui_node_canvas_t *canvas) {
	ui_t *current = ui_get_current();
	for (int i = 0; i < canvas->nodes->length; ++i) {
		ui_node_t *node = canvas->nodes->buffer[i];
		if (!(node->flags & UI_NODE_FLAG_DOT) && !ui_node_is_frame(node) &&
		    ui_input_in_rect(current->_window_x + UI_NODE_X(node), current->_window_y + UI_NODE_Y(node), UI_NODE_W(node), UI_NODE_H(canvas, node))) {
			return node;
		}
	}
	for (int i = 0; i < canvas->nodes->length; ++i) {
		ui_node_t *node = canvas->nodes->buffer[i];
		if ((node->flags & UI_NODE_FLAG_DOT) && ui_dot_hit(node)) {
			return node;
		}
	}
	return NULL;
}

static void ui_dot_label_rect(ui_node_t *node, char *text, float *x, float *y, float *w, float *h) {
	ui_t *current = ui_get_current();
	float cx;
	float cy;
	ui_node_dot_center(node, &cx, &cy);
	*w = draw_string_width(current->ops->font, current->font_size, text);
	*h = draw_font_height(current->ops->font, current->font_size);
	*y = cy - *h / 2.0;
	*x = node->outputs->length > 0 ? cx - ui_dot_ring_radius() - ui_p(1) - *w : cx + ui_dot_ring_radius() + ui_p(1);
}

void ui_nodes_dot_edit_label(ui_node_t *node) {
	ui_dot_edit_id       = node->id;
	ui_dot_edit_pending  = true;
	ui_dot_edit_original = string_copy(ui_dot_label(node));
	ui_dot_edit_text     = string_copy(ui_dot_edit_original);
}

void ui_node_draw_order(ui_node_t **nodes, int length, int *order) {
	int k = 0;
	for (int i = 0; i < length; ++i) {
		if (nodes[i]->flags & UI_NODE_FLAG_DOT) {
			order[k++] = i;
		}
	}
	for (int i = 0; i < length; ++i) {
		if (!(nodes[i]->flags & UI_NODE_FLAG_DOT)) {
			order[k++] = i;
		}
	}
}

static bool ui_regular_node_in_rect(ui_node_canvas_t *canvas, float x, float y, float w, float h) {
	for (int i = 0; i < canvas->nodes->length; ++i) {
		ui_node_t *n = canvas->nodes->buffer[i];
		if ((n->flags & UI_NODE_FLAG_DOT) || ui_node_is_frame(n)) {
			continue;
		}
		if (UI_NODE_X(n) < x + w && UI_NODE_X(n) + UI_NODE_W(n) > x && UI_NODE_Y(n) < y + h && UI_NODE_Y(n) + UI_NODE_H(canvas, n) > y) {
			return true;
		}
	}
	return false;
}

bool ui_mouse_over_regular_node(ui_node_canvas_t *canvas) {
	ui_t *current = ui_get_current();
	return ui_regular_node_in_rect(canvas, current->input_x - current->_window_x, current->input_y - current->_window_y, 0.01, 0.01);
}

void ui_node_draw_dot(ui_node_canvas_t *canvas, ui_node_t *node, bool overlay_pass) {
	ui_t *current = ui_get_current();
	float wx      = current->_window_x;
	float wy      = current->_window_y;
	float cx;
	float cy;
	ui_node_dot_center(node, &cx, &cy);
	float r        = UI_DOT_SIZE() / 2.0;
	bool  receiver = node->outputs->length > 0;
	bool  editing  = ui_dot_edit_id == node->id;
	bool  selected = ui_is_selected(node);
	if (overlay_pass && editing) {
		return;
	}

	ui_node_socket_t *soc   = receiver ? node->outputs->buffer[0] : node->inputs->length > 0 ? node->inputs->buffer[0] : NULL;
	int               state = ui_nodes_on_dot_state != NULL ? ui_nodes_on_dot_state(node) : 0;
	uint32_t          color = (state & UI_DOT_ERROR) ? 0xffd23c3c : soc != NULL ? soc->color : current->ops->theme->LABEL_COL;

	char *text = ui_dot_label(node);
	float lx;
	float ly;
	float lw;
	float lh;
	ui_dot_label_rect(node, text, &lx, &ly, &lw, &lh);
	if (overlay_pass) {
		float rr  = ui_dot_ring_radius();
		float bx  = lx < cx - rr ? lx : cx - rr;
		float bx2 = lx + lw > cx + rr ? lx + lw : cx + rr;
		float by  = ly < cy - rr ? ly : cy - rr;
		float by2 = ly + lh > cy + rr ? ly + lh : cy + rr;
		if (UI_NODE_X(node) < bx) {
			bx = UI_NODE_X(node);
		}
		if (UI_NODE_X(node) + UI_NODE_W(node) > bx2) {
			bx2 = UI_NODE_X(node) + UI_NODE_W(node);
		}
		if (ui_regular_node_in_rect(canvas, bx, by, bx2 - bx, by2 - by)) {
			return;
		}
	}
	if (!editing) {
		if (selected || (state & UI_DOT_PARTNER)) {
			// Hides the selection lines under the label
			draw_set_color(current->ops->theme->WINDOW_BG_COL);
			draw_filled_rect(lx - ui_p(2), ly - ui_p(1), lw + ui_p(4), lh + ui_p(2));
		}
		draw_set_color((state & UI_DOT_ERROR) ? color : current->ops->theme->LABEL_COL);
		draw_string(text, lx, ly);
		if (!overlay_pass && current->input_enabled && current->input_started && ui_input_in_rect(wx + lx, wy + ly, lw, lh) &&
		    !ui_mouse_over_regular_node(canvas)) {
			ui_dot_label_pressed = true;
			double now           = iron_time();
			if (ui_dot_click_id == node->id && now - ui_dot_click_time < 0.4) {
				ui_dot_click_id = -1;
				if (ui_nodes_on_dot_label_double_click != NULL) {
					ui_nodes_on_dot_label_double_click(node);
				}
			}
			else {
				ui_dot_click_id   = node->id;
				ui_dot_click_time = now;
			}
		}
	}

	{
		float sx = receiver ? UI_NODE_X(node) + UI_NODE_W(node) : UI_NODE_X(node);
		float sy = cy;
		draw_set_color(color);
		draw_line_aa(receiver ? cx + r - ui_p(1.6) : cx, cy, sx, sy, ui_p(2.5));
		if (soc != NULL) {
			draw_set_color(soc->color);
			draw_scaled_image(&ui_socket_image, sx - ui_p(6), sy - ui_p(6), ui_p(12), ui_p(12));
		}
	}

	if (receiver) {
		float ro = r;
		float ri = r - ui_p(3.2);
		int   n  = 16;
		draw_set_color(color);
		for (int i = 0; i < n; ++i) {
			float a0 = -3.14159265f / 2.0f + 3.14159265f * i / n;
			float a1 = -3.14159265f / 2.0f + 3.14159265f * (i + 1) / n;
			draw_filled_triangle(cx + cosf(a0) * ro, cy + sinf(a0) * ro, cx + cosf(a1) * ro, cy + sinf(a1) * ro, cx + cosf(a0) * ri, cy + sinf(a0) * ri);
			draw_filled_triangle(cx + cosf(a0) * ri, cy + sinf(a0) * ri, cx + cosf(a1) * ro, cy + sinf(a1) * ro, cx + cosf(a1) * ri, cy + sinf(a1) * ri);
		}
	}
	else {
		draw_set_color(color);
		draw_filled_circle(cx, cy, r, 0);
		draw_set_color(0xff141414);
		draw_circle(cx, cy, r - ui_p(1.5), 0, ui_p(1.5));
	}
	if (selected || (state & UI_DOT_PARTNER)) {
		draw_set_color(current->ops->theme->HIGHLIGHT_COL);
		draw_circle(cx, cy, ui_dot_ring_radius() - ui_p(1), 0, selected ? ui_p(2) : ui_p(1.2));
	}

	if (editing && !overlay_pass) {
		float _x    = current->_x;
		float _y    = current->_y;
		float _w    = current->_w;
		float fw    = lw + ui_p(30) > ui_p(110) ? lw + ui_p(30) : ui_p(110);
		current->_x = receiver ? lx + lw - fw : lx;
		current->_y = cy - UI_ELEMENT_H() / 2.0;
		current->_w = fw;
		if (ui_dot_edit_pending) {
			ui_dot_edit_pending = false;
			ui_start_text_edit(&ui_dot_edit_text, UI_ALIGN_LEFT);
		}
		ui_text_input(&ui_dot_edit_text, "", UI_ALIGN_LEFT, true, false);
		current->_x = _x;
		current->_y = _y;
		current->_w = _w;
		if (current->text_selected_id != ui_widget_id(&ui_dot_edit_text, UI_ID_TEXT)) {
			ui_dot_edit_id = -1;
			if (strcmp(ui_dot_edit_text, ui_dot_edit_original) != 0 && ui_nodes_on_dot_label_edited != NULL) {
				ui_nodes_on_dot_label_edited(node, ui_dot_edit_text);
			}
		}
	}
}

bool ui_node_culled(ui_node_canvas_t *canvas, ui_node_t *node) {
	ui_t *current = ui_get_current();
	return UI_NODE_X(node) > current->_window_w || UI_NODE_X(node) + UI_NODE_W(node) < 0 || UI_NODE_Y(node) > current->_window_h ||
	       UI_NODE_Y(node) + UI_NODE_H(canvas, node) < 0;
}
