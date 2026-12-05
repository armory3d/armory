// A frame is a node of type FRAME. Its height and member ids are kept as the text "<height> <id> <id> ..." in a hidden button,
// so the saved node format does not change.

#include "iron_ui.h"

#include "iron_string.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UI_FRAME_TYPE             "FRAME"
#define UI_FRAME_MAX_SIZE         1.0e6f
#define UI_FRAME_DEFAULT_COLOR    2
#define UI_FRAME_DEFAULT_W        360.0f
#define UI_FRAME_DEFAULT_H        240.0f
#define UI_FRAME_MARGIN           24.0f
#define UI_FRAME_LABEL_STOP       1.25f
#define UI_FRAME_LABEL_MIN_SCREEN 1.0f
#define UI_FRAME_LABEL_MAX_H      0.25f
#define UI_FRAME_LABEL_MIN_STOP   (-6)

const uint32_t ui_frame_palette[UI_FRAME_PALETTE_COUNT] = {
    0xff4982a0, // Blue
    0xffb34f5a, // Red
    0xff62676d, // Grey
    0xff448c6d, // Green
    0xff522c99, // Purple
    0xffc78a29, // Orange
    0xff3a9a96, // Teal
};

bool ui_node_is_frame(ui_node_t *n) {
	return n != NULL && n->type != NULL && strcmp(n->type, UI_FRAME_TYPE) == 0;
}

static ui_node_t *ui_frame_find(ui_node_canvas_t *c, int id) {
	for (int i = 0; i < c->nodes->length; ++i) {
		if (c->nodes->buffer[i]->id == id) {
			return c->nodes->buffer[i];
		}
	}
	return NULL;
}

static ui_node_button_t *ui_frame_button(ui_node_t *f) {
	if (f->buttons == NULL) {
		return NULL;
	}
	for (int i = 0; i < f->buttons->length; ++i) {
		ui_node_button_t *b = f->buttons->buffer[i];
		if (b->type != NULL && strcmp(b->type, UI_FRAME_TYPE) == 0) {
			return b;
		}
	}
	return NULL;
}

static int ui_frame_read(ui_node_t *f, int *ids, int max, float *height) {
	if (height != NULL) {
		*height = 0.0f;
	}
	ui_node_button_t *b = ui_frame_button(f);
	if (b == NULL || b->data == NULL || b->data->buffer == NULL) {
		return 0;
	}
	const char *s     = (const char *)b->data->buffer;
	int         len   = b->data->length;
	int         pos   = 0;
	int         count = 0;
	bool        first = true;
	while (pos < len) {
		while (pos < len && (s[pos] == ' ' || s[pos] == '\n')) {
			pos++;
		}
		if (pos >= len || s[pos] == '\0') {
			break;
		}
		char tok[64];
		int  n = 0;
		while (pos < len && s[pos] != ' ' && s[pos] != '\n' && s[pos] != '\0') {
			if (n < 63) {
				tok[n++] = s[pos];
			}
			pos++;
		}
		tok[n] = '\0';
		if (first) {
			first = false;
			if (height != NULL) {
				float h = (float)atof(tok);
				*height = (isfinite(h) && h > 0.0f && h < UI_FRAME_MAX_SIZE) ? h : 0.0f;
			}
		}
		else if (ids != NULL && count < max) {
			ids[count++] = atoi(tok);
		}
		else if (ids == NULL) {
			count++;
		}
	}
	return count;
}

float ui_frame_get_height(ui_node_t *f) {
	float h = 0.0f;
	ui_frame_read(f, NULL, 0, &h);
	return h;
}

static void ui_frame_set_data(ui_node_t *f, const int *ids, int count, float height) {
	ui_node_button_t *b = ui_frame_button(f);
	if (b == NULL) {
		b                = calloc(1, sizeof(ui_node_button_t));
		b->name          = string_copy("frame");
		b->type          = string_copy(UI_FRAME_TYPE);
		b->output        = -1;
		b->default_value = f32_array_create_x(0.0f);
		if (f->buttons == NULL) {
			f->buttons = (ui_node_button_array_t *)any_array_create_from_raw((void *[]){}, 0);
		}
		any_array_push((any_array_t *)f->buttons, b);
	}
	size_t cap = 32 + (size_t)count * 12;
	char  *buf = malloc(cap);
	int    len = snprintf(buf, cap, "%.9g", height);
	for (int i = 0; i < count; ++i) {
		len += snprintf(buf + len, cap - len, " %d", ids[i]);
	}
	// With the terminator: copy and paste encode it as a string
	uint32_t size = (uint32_t)len + 1;
	// Capacity 0: the buffer points into an armpack blob
	if (b->data != NULL && b->data->capacity > 0) {
		if (b->data->capacity < size) {
			u8_array_resize(b->data, size);
		}
		memcpy(b->data->buffer, buf, size);
		b->data->length = size;
	}
	else {
		b->data = u8_array_create_from_raw((uint8_t *)buf, size);
	}
	free(buf);
}

static bool ui_frame_has_member(ui_node_t *f, int id) {
	int ids[UI_FRAME_MAX_MEMBERS];
	int n = ui_frame_read(f, ids, UI_FRAME_MAX_MEMBERS, NULL);
	for (int i = 0; i < n; ++i) {
		if (ids[i] == id) {
			return true;
		}
	}
	return false;
}

static void ui_frame_remove_member(ui_node_t *f, int id) {
	int   ids[UI_FRAME_MAX_MEMBERS];
	float h = 0.0f;
	int   n = ui_frame_read(f, ids, UI_FRAME_MAX_MEMBERS, &h);
	int   k = 0;
	for (int i = 0; i < n; ++i) {
		if (ids[i] != id) {
			ids[k++] = ids[i];
		}
	}
	if (k != n) {
		ui_frame_set_data(f, ids, k, h);
	}
}

void ui_frame_remap_members(ui_node_t *f, const int *old_ids, const int *new_ids, int count) {
	int   ids[UI_FRAME_MAX_MEMBERS];
	float h = 0.0f;
	int   n = ui_frame_read(f, ids, UI_FRAME_MAX_MEMBERS, &h);
	int   k = 0;
	for (int i = 0; i < n; ++i) {
		for (int j = 0; j < count; ++j) {
			if (old_ids[j] == ids[i]) {
				ids[k++] = new_ids[j];
				break;
			}
		}
	}
	ui_frame_set_data(f, ids, k, h);
}

ui_node_t *ui_frame_new(int id, float x, float y) {
	ui_node_t *f = calloc(1, sizeof(ui_node_t));
	f->id        = id;
	f->name      = string_copy("Frame");
	f->type      = string_copy(UI_FRAME_TYPE);
	f->x         = x;
	f->y         = y;
	f->color     = ui_frame_palette[UI_FRAME_DEFAULT_COLOR];
	f->inputs    = (ui_node_socket_array_t *)any_array_create_from_raw((void *[]){}, 0);
	f->outputs   = (ui_node_socket_array_t *)any_array_create_from_raw((void *[]){}, 0);
	f->buttons   = (ui_node_button_array_t *)any_array_create_from_raw((void *[]){}, 0);
	f->width     = UI_FRAME_DEFAULT_W;
	f->flags     = UI_NODE_FLAG_NONE;
	ui_frame_set_data(f, NULL, 0, UI_FRAME_DEFAULT_H);
	return f;
}

ui_node_t *ui_frame_of(ui_node_canvas_t *c, int id) {
	if (ui_node_is_frame(ui_frame_find(c, id))) {
		return NULL;
	}
	for (int i = 0; i < c->nodes->length; ++i) {
		ui_node_t *f = c->nodes->buffer[i];
		if (ui_node_is_frame(f) && f->id != id && ui_frame_has_member(f, id)) {
			return f;
		}
	}
	return NULL;
}

static bool ui_frame_id_in(const int *ids, int count, int id) {
	for (int i = 0; i < count; ++i) {
		if (ids[i] == id) {
			return true;
		}
	}
	return false;
}

void ui_frame_leave(ui_node_canvas_t *c, int id) {
	for (int i = 0; i < c->nodes->length; ++i) {
		ui_node_t *f = c->nodes->buffer[i];
		if (ui_node_is_frame(f)) {
			ui_frame_remove_member(f, id);
		}
	}
}

int ui_frame_free_nodes(ui_node_canvas_t *c, const int *ids, int count, int *out) {
	int n = 0;
	for (int i = 0; i < count; ++i) {
		if (ui_frame_find(c, ids[i]) != NULL && !ui_node_is_frame(ui_frame_find(c, ids[i])) && ui_frame_of(c, ids[i]) == NULL &&
		    !ui_frame_id_in(out, n, ids[i])) {
			out[n++] = ids[i];
		}
	}
	return n;
}

void ui_frame_join(ui_node_canvas_t *c, ui_node_t *frame, const int *ids, int count) {
	int   members[UI_FRAME_MAX_MEMBERS];
	float h     = 0.0f;
	int   n     = ui_frame_read(frame, members, UI_FRAME_MAX_MEMBERS, &h);
	int   added = n;
	int   moved[UI_FRAME_MAX_MEMBERS];
	int   moved_n = 0;
	for (int i = 0; i < count; ++i) {
		int id = ids[i];
		if (id == frame->id || ui_frame_find(c, id) == NULL || ui_node_is_frame(ui_frame_find(c, id)) || ui_frame_id_in(moved, moved_n, id)) {
			continue;
		}
		ui_node_t *parent = ui_frame_of(c, id);
		if (parent != NULL && ui_frame_id_in(ids, count, parent->id)) {
			continue; // Moves with its frame
		}
		if (!ui_frame_id_in(members, n, id)) {
			if (n >= UI_FRAME_MAX_MEMBERS) {
				continue;
			}
			members[n++] = id;
		}
		moved[moved_n++] = id;
	}
	for (int i = 0; i < c->nodes->length && moved_n > 0; ++i) {
		ui_node_t *f = c->nodes->buffer[i];
		if (f == frame || !ui_node_is_frame(f)) {
			continue;
		}
		int   others[UI_FRAME_MAX_MEMBERS];
		float fh = 0.0f;
		int   m  = ui_frame_read(f, others, UI_FRAME_MAX_MEMBERS, &fh);
		int   k  = 0;
		for (int j = 0; j < m; ++j) {
			if (!ui_frame_id_in(moved, moved_n, others[j])) {
				others[k++] = others[j];
			}
		}
		if (k != m) {
			ui_frame_set_data(f, others, k, fh);
		}
	}
	if (n != added) {
		ui_frame_set_data(frame, members, n, h);
	}
}

int ui_frame_drag_set(ui_node_canvas_t *c, const int *selected, int count, int *out, int max) {
	int n = 0;
	for (int i = 0; i < count && n < max; ++i) {
		if (!ui_frame_id_in(out, n, selected[i])) {
			out[n++] = selected[i];
		}
	}
	int selected_n = n;
	for (int i = 0; i < selected_n; ++i) {
		ui_node_t *f = ui_frame_find(c, out[i]);
		if (!ui_node_is_frame(f)) {
			continue;
		}
		int ids[UI_FRAME_MAX_MEMBERS];
		int m = ui_frame_read(f, ids, UI_FRAME_MAX_MEMBERS, NULL);
		for (int j = 0; j < m && n < max; ++j) {
			if (ui_frame_find(c, ids[j]) != NULL && !ui_node_is_frame(ui_frame_find(c, ids[j])) && !ui_frame_id_in(out, n, ids[j])) {
				out[n++] = ids[j];
			}
		}
	}
	return n;
}

ui_node_t *ui_frame_drop_target(ui_node_canvas_t *c, float x, float y, const int *drag_ids, int count) {
	ui_node_t *best      = NULL;
	float      best_area = 0.0f;
	for (int i = 0; i < c->nodes->length; ++i) {
		ui_node_t *f = c->nodes->buffer[i];
		if (!ui_node_is_frame(f)) {
			continue;
		}
		float w = f->width, h = ui_frame_get_height(f);
		if (x < f->x || x > f->x + w || y < f->y || y > f->y + h) {
			continue;
		}
		if (ui_frame_id_in(drag_ids, count, f->id)) {
			continue;
		}
		if (best == NULL || w * h < best_area) {
			best      = f;
			best_area = w * h;
		}
	}
	if (best == NULL) {
		return NULL;
	}
	for (int j = 0; j < count; ++j) {
		ui_node_t *n = ui_frame_find(c, drag_ids[j]);
		if (n == NULL || ui_node_is_frame(n) || ui_frame_has_member(best, drag_ids[j])) {
			continue;
		}
		ui_node_t *home = ui_frame_of(c, drag_ids[j]);
		if (home != NULL && ui_frame_id_in(drag_ids, count, home->id)) {
			continue;
		}
		return best;
	}
	return NULL;
}

static float ui_frame_member_w(ui_node_canvas_t *c, ui_node_t *n, ui_frame_node_metric_t node_w) {
	if (node_w != NULL) {
		return node_w(c, n);
	}
	return n->width != 0 ? n->width : 140.0f;
}

static bool ui_frame_differs(float a, float b) {
	return !(fabsf(a - b) <= 0.01f); // nan differs
}

// node_h, node_top and node_w give the height, the preview above and the width of a node in canvas units; node_w may be NULL (stored width)
void ui_frame_fit(ui_node_canvas_t *c, ui_frame_node_metric_t node_h, ui_frame_node_metric_t node_top, ui_frame_node_metric_t node_w) {
	for (int i = 0; i < c->nodes->length; ++i) {
		ui_node_t *f = c->nodes->buffer[i];
		if (!ui_node_is_frame(f)) {
			continue;
		}
		int   ids[UI_FRAME_MAX_MEMBERS];
		float stored_h = 0.0f;
		int   count    = ui_frame_read(f, ids, UI_FRAME_MAX_MEMBERS, &stored_h);
		int   valid    = 0;
		float minx = 0, miny = 0, maxx = 0, maxy = 0;
		for (int j = 0; j < count; ++j) {
			ui_node_t *m = ids[j] != f->id ? ui_frame_find(c, ids[j]) : NULL;
			if (m == NULL || ui_node_is_frame(m)) {
				continue;
			}
			ids[valid++] = ids[j];
			float mw     = ui_frame_member_w(c, m, node_w);
			float mh     = node_h(c, m);
			float mtop   = m->y - (node_top == NULL ? 0.0f : node_top(c, m));
			if (valid == 1) {
				minx = m->x;
				miny = mtop;
				maxx = m->x + mw;
				maxy = m->y + mh;
			}
			else {
				minx = fminf(minx, m->x);
				miny = fminf(miny, mtop);
				maxx = fmaxf(maxx, m->x + mw);
				maxy = fmaxf(maxy, m->y + mh);
			}
		}
		float h = stored_h > 0.0f ? stored_h : UI_FRAME_DEFAULT_H;
		if (valid > 0) {
			float nx = minx - UI_FRAME_MARGIN;
			float ny = miny - UI_FRAME_MARGIN - UI_FRAME_HEADER;
			float nw = fminf(maxx - minx + UI_FRAME_MARGIN * 2.0f, UI_FRAME_MAX_SIZE - 1.0f);
			h        = fminf(maxy - miny + UI_FRAME_MARGIN * 2.0f + UI_FRAME_HEADER, UI_FRAME_MAX_SIZE - 1.0f);
			f->x     = nx;
			f->y     = ny;
			f->width = nw;
		}
		else if (!(f->width > 0.0f && f->width < UI_FRAME_MAX_SIZE)) {
			f->width = UI_FRAME_DEFAULT_W;
		}
		if (valid != count || ui_frame_differs(h, stored_h)) {
			ui_frame_set_data(f, ids, valid, h);
		}
	}
}

ui_frame_hit_t ui_frame_hit(float x, float y, float w, float h, float px, float py, float header_h, float edge) {
	float half = edge * 0.5f;
	if (px < x - half || px > x + w + half || py < y - half || py > y + h + half) {
		return UI_FRAME_HIT_NONE;
	}
	if (px >= x && px <= x + w && py >= y && py <= y + header_h) {
		return UI_FRAME_HIT_HEADER;
	}
	if (px < x + half || px > x + w - half || py < y + half || py > y + h - half) {
		return UI_FRAME_HIT_EDGE;
	}
	return UI_FRAME_HIT_NONE; // The body is click through
}

void ui_frame_label_plate(float scale, float size, int *px, float *text_y, float *plate_y, float *plate_h) {
	*px      = (int)(size * scale + 0.5f);
	*px      = *px < 1 ? 1 : *px;
	*text_y  = UI_FRAME_LABEL_PAD * 0.6f * scale;
	*plate_y = *text_y - 2.0f * scale;
	*plate_h = *px * 1.35f;
}

// The enlarged label plate is part of the header
float ui_frame_header_band(float scale, float size) {
	int   px;
	float text_y, plate_y, plate_h;
	ui_frame_label_plate(scale, size, &px, &text_y, &plate_y, &plate_h);
	return fmaxf(UI_FRAME_HEADER * scale, plate_y + plate_h);
}

float ui_frame_label_size(float base, float zoom, float frame_w, float frame_h, float text_w) {
	if (zoom <= 0.0f) {
		zoom = 1.0f;
	}
	// On screen max(base * zoom, min_screen), in stops to limit the font sizes
	float want = fmaxf(base, base * UI_FRAME_LABEL_MIN_SCREEN / zoom);
	float step = logf(UI_FRAME_LABEL_STOP);
	int   k    = (int)ceilf(logf(want / base) / step - 0.0001f);
	float cap  = 1.0e30f;
	if (text_w > 0.0f) {
		cap = fminf(cap, base * (frame_w - UI_FRAME_LABEL_PAD * 2.0f) / text_w);
	}
	cap = fminf(cap, frame_h * UI_FRAME_LABEL_MAX_H);
	if (cap < base * powf(UI_FRAME_LABEL_STOP, (float)k)) {
		int kc = (int)floorf(logf(fmaxf(cap, 0.0001f) / base) / step + 0.0001f);
		k      = kc < UI_FRAME_LABEL_MIN_STOP ? UI_FRAME_LABEL_MIN_STOP : kc;
	}
	return base * powf(UI_FRAME_LABEL_STOP, (float)k);
}
