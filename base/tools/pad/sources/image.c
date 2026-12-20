// Image viewer and editor

#define IMAGE_UNDO_MAX    8
#define IMAGE_JPG_QUALITY 90

#define IMAGE_EDGE_LEFT   1
#define IMAGE_EDGE_RIGHT  2
#define IMAGE_EDGE_TOP    4
#define IMAGE_EDGE_BOTTOM 8

static i32 image_cursor = IRON_CURSOR_ARROW;

static void image_set_cursor(i32 cursor) {
	if (image_cursor != cursor) {
		image_cursor = cursor;
		iron_mouse_set_cursor(cursor);
	}
}

typedef struct image_undo {
	u8  *pixels;
	i32  w;
	i32  h;
	bool modified;
} image_undo_t;

struct image_doc {
	u8          *pixels; // RGBA8 pixels
	i32          w;
	i32          h;
	bool         modified;
	bool         view_init;
	f32          zoom;
	f32          pan_x;
	f32          pan_y;
	bool         panning;
	bool         selecting;
	bool         has_sel;
	f32          sel_start_x;
	f32          sel_start_y;
	i32          sel_x;
	i32          sel_y;
	i32          sel_w;
	i32          sel_h;
	i32          sel_drag_edges;
	i32          sel_orig_x0;
	i32          sel_orig_y0;
	i32          sel_orig_x1;
	i32          sel_orig_y1;
	f32          sel_drag_off_x;
	f32          sel_drag_off_y;
	image_undo_t undo[IMAGE_UNDO_MAX];
	i32          undo_count;
	char         status[128];
	f64          status_time;
};

static bool image_is_jpg_path(char *path) {
	i32 dot = string_last_index_of(path, ".");
	i32 len = string_length(path);
	if (dot < 0 || len - dot > 6) {
		return false;
	}
	char ext[8];
	for (i32 i = dot; i <= len; ++i) {
		ext[i - dot] = tolower(path[i]);
	}
	return string_equals(ext, ".jpg") || string_equals(ext, ".jpeg");
}

static void image_set_status(image_doc_t *doc, char *msg) {
	snprintf(doc->status, sizeof(doc->status), "%s", msg);
	doc->status_time = iron_time();
}

static void image_upload_texture(editor_buffer_t *b, bool in_draw) {
	image_doc_t *doc = b->image_doc;
	if (in_draw) {
		draw_end();
	}
	if (b->image != NULL) {
		gpu_delete_texture(b->image);
	}
	buffer_t buf = {.buffer = doc->pixels, .length = (u32)(doc->w * doc->h * 4), .capacity = (u32)(doc->w * doc->h * 4)};
	b->image     = gpu_create_texture_from_bytes_raw(&buf, doc->w, doc->h, GPU_TEXTURE_FORMAT_RGBA32);
	if (in_draw) {
		draw_begin(&g_ui->current_window->texture, false, 0);
	}
}

bool image_open(editor_buffer_t *b, char *path) {
	buffer_t           *blob = iron_load_blob(path);
	iron_image_pixels_t pixels;
	bool                decoded = blob != NULL && iron_decode_image(blob, path, &pixels);
	if (blob != NULL) {
		iron_delete_blob(blob);
	}
	if (!decoded) {
		return false;
	}
	if (pixels.width <= 0 || pixels.height <= 0 || pixels.width > 16384 || pixels.height > 16384) { // Texture size limit
		free(pixels.data);
		return false;
	}
	image_doc_t *doc = calloc(1, sizeof(image_doc_t));
	doc->pixels      = pixels.data;
	doc->w           = pixels.width;
	doc->h           = pixels.height;
	b->image_doc     = doc;
	image_upload_texture(b, false);
	return true;
}

void image_free(editor_buffer_t *b) {
	image_set_cursor(IRON_CURSOR_ARROW);
	if (b->image != NULL) {
		gpu_delete_texture(b->image);
		b->image = NULL;
	}
	if (b->image_doc != NULL) {
		image_doc_t *doc = b->image_doc;
		free(doc->pixels);
		for (i32 i = 0; i < doc->undo_count; ++i) {
			free(doc->undo[i].pixels);
		}
		free(doc);
		b->image_doc = NULL;
	}
}

bool image_is_modified(editor_buffer_t *b) {
	return b != NULL && b->image_doc != NULL && b->image_doc->modified;
}

// Opens the next (dir > 0) or previous (dir < 0) jpg/png image in the same folder
void image_open_adjacent(editor_buffer_t *b, i32 dir) {
	if (b == NULL || b->path == NULL || dir == 0) {
		return;
	}
	i32   slash = string_last_index_of(b->path, PATH_SEP);
	char *dir_path;
	if (slash < 0) {
		dir_path = string_copy(".");
	}
	else if (slash == 0) {
		dir_path = substring(b->path, 0, 1);
	}
#ifdef IRON_WINDOWS
	else if (slash == 2 && b->path[1] == ':') {
		dir_path = substring(b->path, 0, 3);
	}
#endif
	else {
		dir_path = substring(b->path, 0, slash);
	}
	char *name = slash >= 0 ? b->path + slash + 1 : b->path;

	any_array_t *files  = file_read_directory(dir_path);
	any_array_t *images = any_array_create(0);
	i32          idx    = -1;
	for (i32 i = 0; i < (i32)files->length; ++i) {
		char *entry = files->buffer[i];
		if (entry[0] == '\0' || !editor_is_image(entry)) {
			continue;
		}
		char *full = slash >= 0 ? path_join(dir_path, entry) : string_copy(entry);
		bool  is_d = iron_is_directory(full);
		free(full);
		if (is_d) {
			continue;
		}
		if (string_equals(entry, name)) {
			idx = (i32)images->length;
		}
		any_array_push(images, entry);
	}

	i32 count = (i32)images->length;
	if (count > 1 || (count == 1 && idx < 0)) {
		i32 tries    = idx >= 0 ? count - 1 : count;
		i32 next_idx = idx >= 0 ? idx : (dir > 0 ? count - 1 : 0);
		for (i32 step = 0; step < tries; ++step) {
			next_idx        = (next_idx + dir + count) % count;
			char *next_name = images->buffer[next_idx];
			char *next_path = slash >= 0 ? path_join(dir_path, next_name) : string_copy(next_name);
			editor_open(next_path);
			free(next_path);
			if (editor_current != b) {
				break;
			}
		}
	}

	array_delete(images);
	string_split_free(files);
	free(dir_path);
}

static void image_write_file(char *path, image_doc_t *doc, bool as_jpg) {
	buffer_t buf = {.buffer = doc->pixels, .length = (u32)(doc->w * doc->h * 4), .capacity = (u32)(doc->w * doc->h * 4)};
	if (as_jpg) {
		iron_write_jpg(path, &buf, doc->w, doc->h, 0, IMAGE_JPG_QUALITY);
	}
	else {
		iron_write_png(path, &buf, doc->w, doc->h, 0);
	}
}

// Saves in place in the active file's format
void image_save(editor_buffer_t *b) {
	if (b == NULL || b->image_doc == NULL) {
		return;
	}
	image_doc_t *doc = b->image_doc;
	image_write_file(b->path, doc, image_is_jpg_path(b->path));
	doc->modified = false;
	image_set_status(doc, string_tmp("Saved %s", pad_file_name(b->path)));
	pad_saved(b->path);
}

// Saves a copy with an incrementing "_00N" suffix next to the active file
static void image_save_copy(editor_buffer_t *b) {
	if (b == NULL || b->image_doc == NULL) {
		return;
	}
	image_doc_t *doc   = b->image_doc;
	char        *path  = b->path;
	i32          slash = string_last_index_of(path, PATH_SEP);
	i32          dot   = string_last_index_of(path, ".");
	i32          stem  = dot > slash ? dot : string_length(path);
	char        *ext   = dot > slash ? path + dot : "";

	// Strip an existing "_NNN" suffix so repeated copies become _001, _002, ...
	i32 base_len = stem;
	if (base_len - 4 > slash + 1 && path[base_len - 4] == '_' && path[base_len - 3] >= '0' && path[base_len - 3] <= '9' && path[base_len - 2] >= '0' &&
	    path[base_len - 2] <= '9' && path[base_len - 1] >= '0' && path[base_len - 1] <= '9') {
		base_len -= 4;
	}

	char *base      = substring(path, 0, base_len);
	char *copy_path = NULL;
	for (i32 n = 1; n < 10000; ++n) {
		char *candidate = string_tmp("%s_%03d%s", base, n, ext);
		if (!iron_file_exists(candidate)) {
			copy_path = candidate;
			break;
		}
	}
	free(base);
	if (copy_path == NULL) {
		return;
	}
	image_write_file(copy_path, doc, image_is_jpg_path(copy_path));
	image_set_status(doc, string_tmp("Saved %s", pad_file_name(copy_path)));
	browser_refresh();
	pad_saved(copy_path);
}

// Saves as JPG: overwrites in place if active file is JPG, or saves as <name>.jpg if PNG
static void image_save_jpg(editor_buffer_t *b) {
	if (b == NULL || b->image_doc == NULL) {
		return;
	}
	image_doc_t *doc    = b->image_doc;
	bool         is_jpg = image_is_jpg_path(b->path);
	char        *target = b->path;
	if (!is_jpg) {
		i32   slash = string_last_index_of(b->path, PATH_SEP);
		i32   dot   = string_last_index_of(b->path, ".");
		i32   stem  = dot > slash ? dot : string_length(b->path);
		char *base  = substring(b->path, 0, stem);
		target      = string_tmp("%s.jpg", base);
		free(base);
	}
	image_write_file(target, doc, true);
	if (is_jpg) {
		doc->modified = false;
	}
	image_set_status(doc, string_tmp("Saved %s", pad_file_name(target)));
	browser_refresh();
	pad_saved(target);
}

static void image_crop_rect(editor_buffer_t *b, i32 sx, i32 sy, i32 sw, i32 sh) {
	image_doc_t *doc = b->image_doc;
	if (sx < 0) {
		sw += sx;
		sx = 0;
	}
	if (sy < 0) {
		sh += sy;
		sy = 0;
	}
	if (sx + sw > doc->w) {
		sw = doc->w - sx;
	}
	if (sy + sh > doc->h) {
		sh = doc->h - sy;
	}
	if (sw <= 0 || sh <= 0) {
		return;
	}

	u8 *cropped = malloc((size_t)sw * (size_t)sh * 4);
	if (cropped == NULL) {
		return;
	}
	for (i32 row = 0; row < sh; ++row) {
		memcpy(cropped + (size_t)row * (size_t)sw * 4, doc->pixels + ((size_t)(sy + row) * (size_t)doc->w + (size_t)sx) * 4, (size_t)sw * 4);
	}

	// Push current pixels to undo stack
	if (doc->undo_count == IMAGE_UNDO_MAX) {
		free(doc->undo[0].pixels);
		for (i32 i = 1; i < IMAGE_UNDO_MAX; ++i) {
			doc->undo[i - 1] = doc->undo[i];
		}
		doc->undo_count--;
	}
	doc->undo[doc->undo_count++] = (image_undo_t){.pixels = doc->pixels, .w = doc->w, .h = doc->h, .modified = doc->modified};

	doc->pixels         = cropped;
	doc->w              = sw;
	doc->h              = sh;
	doc->modified       = true;
	doc->has_sel        = false;
	doc->selecting      = false;
	doc->sel_drag_edges = 0;
	doc->view_init      = false;
	doc->status[0]      = '\0';
	image_upload_texture(b, true);
	editor_hwnd->redraws = 2;
}

static void image_crop(editor_buffer_t *b) {
	image_doc_t *doc = b->image_doc;
	if (!doc->has_sel) {
		return;
	}
	image_crop_rect(b, doc->sel_x, doc->sel_y, doc->sel_w, doc->sel_h);
}

static void image_trim(editor_buffer_t *b) {
	image_doc_t *doc = b->image_doc;
	if (doc->pixels == NULL || doc->w <= 0 || doc->h <= 0) {
		return;
	}

	i32 min_y = 0;
	while (min_y < doc->h) {
		u8  *row   = doc->pixels + (size_t)min_y * (size_t)doc->w * 4;
		bool found = false;
		for (i32 x = 0; x < doc->w; ++x) {
			if (row[(size_t)x * 4 + 3] > 0) {
				found = true;
				break;
			}
		}
		if (found) {
			break;
		}
		min_y++;
	}
	if (min_y == doc->h) {
		return; // Fully transparent
	}

	i32 max_y = doc->h - 1;
	while (max_y > min_y) {
		u8  *row   = doc->pixels + (size_t)max_y * (size_t)doc->w * 4;
		bool found = false;
		for (i32 x = 0; x < doc->w; ++x) {
			if (row[(size_t)x * 4 + 3] > 0) {
				found = true;
				break;
			}
		}
		if (found) {
			break;
		}
		max_y--;
	}

	i32 min_x = doc->w;
	i32 max_x = -1;
	for (i32 y = min_y; y <= max_y; ++y) {
		u8 *row = doc->pixels + (size_t)y * (size_t)doc->w * 4;
		for (i32 x = 0; x < min_x; ++x) {
			if (row[(size_t)x * 4 + 3] > 0) {
				min_x = x;
				break;
			}
		}
		for (i32 x = doc->w - 1; x > max_x; --x) {
			if (row[(size_t)x * 4 + 3] > 0) {
				max_x = x;
				break;
			}
		}
		if (min_x == 0 && max_x == doc->w - 1) {
			break;
		}
	}

	if (min_x == 0 && min_y == 0 && max_x == doc->w - 1 && max_y == doc->h - 1) {
		return; // No transparent border
	}
	image_crop_rect(b, min_x, min_y, max_x - min_x + 1, max_y - min_y + 1);
}

static void image_undo(editor_buffer_t *b) {
	image_doc_t *doc = b->image_doc;
	if (doc->undo_count == 0) {
		return;
	}
	image_undo_t step = doc->undo[--doc->undo_count];
	free(doc->pixels);
	doc->pixels         = step.pixels;
	doc->w              = step.w;
	doc->h              = step.h;
	doc->modified       = step.modified;
	doc->has_sel        = false;
	doc->selecting      = false;
	doc->sel_drag_edges = 0;
	doc->view_init      = false;
	doc->status[0]      = '\0';
	image_upload_texture(b, true);
	editor_hwnd->redraws = 2;
}

static f32 image_step_zoom(f32 zoom, f32 wheel_delta) {
	static const f32 steps[] = {
	    0.02f, 0.03f, 0.04f, 0.05f, 0.06f, 0.08f, 0.10f, 0.12f, 0.15f, 0.20f, 0.25f, 0.35f, 0.50f, 0.75f, 1.00f, 1.25f, 1.50f,
	    2.00f, 2.50f, 3.00f, 4.00f, 5.00f, 6.00f, 8.00f, 10.0f, 12.5f, 15.0f, 20.0f, 25.0f, 30.0f, 40.0f, 50.0f, 64.0f,
	};
	const i32 count = (i32)(sizeof(steps) / sizeof(steps[0]));
	i32       n     = (i32)roundf(fabsf(wheel_delta));
	if (n < 1) {
		n = 1;
	}
	f32 eps = zoom * 0.005f;
	if (wheel_delta < 0.0f) { // Zoom in
		i32 idx = count - 1;
		for (i32 i = 0; i < count; ++i) {
			if (steps[i] > zoom + eps) {
				idx = i;
				break;
			}
		}
		idx += n - 1;
		if (idx >= count) {
			idx = count - 1;
		}
		return steps[idx];
	}
	else { // Zoom out
		i32 idx = 0;
		for (i32 i = count - 1; i >= 0; --i) {
			if (steps[i] < zoom - eps) {
				idx = i;
				break;
			}
		}
		idx -= n - 1;
		if (idx < 0) {
			idx = 0;
		}
		return steps[idx];
	}
}

static bool image_tool_button(char *text, bool enabled) {
	f32 bw        = draw_string_width(g_ui->ops->font, g_ui->font_size, text) + 20.0f * UI_SCALE();
	f32 bx        = g_ui->_x;
	f32 by        = g_ui->_y;
	g_ui->_w      = (i32)bw;
	g_ui->enabled = enabled;
	bool clicked  = ui_button(text, UI_ALIGN_CENTER, "");
	g_ui->enabled = true;
	g_ui->_x      = bx + bw;
	g_ui->_y      = by;
	return clicked;
}

void image_render(editor_buffer_t *b, i32 w, i32 h) {
	image_doc_t *doc           = b->image_doc;
	editor_hwnd->scroll_offset = 0;

	// Keyboard shortcuts while viewing an image
	if (g_ui->input_enabled && g_ui->is_key_pressed) {
		if (g_ui->is_ctrl_down && g_ui->key_code == KEY_CODE_Z) {
			image_undo(b);
			g_ui->is_key_pressed = false;
			g_ui->key_code       = 0;
		}
		else if (g_ui->is_escape_down) {
			doc->has_sel        = false;
			doc->selecting      = false;
			doc->sel_drag_edges = 0;
		}
	}

	f32 bar_h = UI_ELEMENT_H() + UI_ELEMENT_OFFSET() * 2;
	f32 cy    = bar_h;
	f32 cw    = (f32)w;
	f32 ch    = (f32)h - bar_h;
	if (ch < 1.0f) {
		ch = 1.0f;
	}

	// Fit image into canvas on initial open or after crop
	if (!doc->view_init) {
		f32 pad   = 16.0f * UI_SCALE();
		f32 scale = 1.0f;
		if (cw > pad * 2.0f && doc->w * scale > cw - pad * 2.0f) {
			scale = (cw - pad * 2.0f) / (f32)doc->w;
		}
		if (ch > pad * 2.0f && doc->h * scale > ch - pad * 2.0f) {
			scale = (ch - pad * 2.0f) / (f32)doc->h;
		}
		if (scale <= 0.0f) {
			scale = 1.0f;
		}
		doc->zoom      = scale;
		doc->pan_x     = 0.0f;
		doc->pan_y     = 0.0f;
		doc->view_init = true;
	}

	f32  center_x  = cw * 0.5f;
	f32  center_y  = cy + ch * 0.5f;
	f32  iw        = doc->w * doc->zoom;
	f32  ih        = doc->h * doc->zoom;
	f32  ix        = center_x - iw * 0.5f + doc->pan_x;
	f32  iy        = center_y - ih * 0.5f + doc->pan_y;
	f32  mx        = g_ui->input_x - g_ui->_window_x;
	f32  my        = g_ui->input_y - g_ui->_window_y;
	bool in_canvas = ui_input_in_rect(g_ui->_window_x, g_ui->_window_y + cy, cw, ch);

	// Zoom with mouse wheel toward cursor along clean zoom steps
	if (g_ui->input_enabled && in_canvas && g_ui->input_wheel_delta != 0.0f) {
		f32 img_x    = (mx - ix) / doc->zoom;
		f32 img_y    = (my - iy) / doc->zoom;
		f32 new_zoom = image_step_zoom(doc->zoom, g_ui->input_wheel_delta);
		doc->zoom    = new_zoom;
		doc->pan_x   = mx - img_x * new_zoom - (center_x - doc->w * new_zoom * 0.5f);
		doc->pan_y   = my - img_y * new_zoom - (center_y - doc->h * new_zoom * 0.5f);
		iw           = doc->w * doc->zoom;
		ih           = doc->h * doc->zoom;
		ix           = center_x - iw * 0.5f + doc->pan_x;
		iy           = center_y - ih * 0.5f + doc->pan_y;
	}

	// Pan with right mouse button down
	if (g_ui->input_enabled && g_ui->input_started_r && in_canvas) {
		doc->panning = true;
	}
	if (doc->panning) {
		if (g_ui->input_down_r) {
			doc->pan_x += g_ui->input_dx;
			doc->pan_y += g_ui->input_dy;
			ix = center_x - iw * 0.5f + doc->pan_x;
			iy = center_y - ih * 0.5f + doc->pan_y;
		}
		else {
			doc->panning = false;
		}
	}

	// Align to integer coordinates matching draw_scaled_image truncation
	f32 dix = floorf(ix);
	f32 diy = floorf(iy);
	f32 diw = floorf(iw);
	f32 dih = floorf(ih);
	if (diw < 1.0f) {
		diw = 1.0f;
	}
	if (dih < 1.0f) {
		dih = 1.0f;
	}

	// Detect hover over existing selection borders for resizing
	i32 hover_edges = 0;
	if (g_ui->input_enabled && in_canvas && doc->has_sel && !doc->selecting && !doc->panning && doc->sel_drag_edges == 0) {
		f32 sx1  = floorf(dix + (f32)doc->sel_x * (diw / (f32)doc->w));
		f32 sy1  = floorf(diy + (f32)doc->sel_y * (dih / (f32)doc->h));
		f32 sx2  = floorf(dix + (f32)(doc->sel_x + doc->sel_w) * (diw / (f32)doc->w));
		f32 sy2  = floorf(diy + (f32)(doc->sel_y + doc->sel_h) * (dih / (f32)doc->h));
		f32 grab = 6.0f * UI_SCALE();
		if (mx >= sx1 - grab && mx <= sx2 + grab && my >= sy1 - grab && my <= sy2 + grab) {
			f32 dl = fabsf(mx - sx1);
			f32 dr = fabsf(mx - sx2);
			if (dl <= grab || dr <= grab) {
				hover_edges |= dl <= dr ? IMAGE_EDGE_LEFT : IMAGE_EDGE_RIGHT;
			}
			f32 dt = fabsf(my - sy1);
			f32 db = fabsf(my - sy2);
			if (dt <= grab || db <= grab) {
				hover_edges |= dt <= db ? IMAGE_EDGE_TOP : IMAGE_EDGE_BOTTOM;
			}
		}
	}

	// Start resizing existing selection or creating a new selection with left mouse button
	if (g_ui->input_enabled && g_ui->input_started && in_canvas) {
		if (hover_edges != 0) {
			f32 sx1             = floorf(dix + (f32)doc->sel_x * (diw / (f32)doc->w));
			f32 sy1             = floorf(diy + (f32)doc->sel_y * (dih / (f32)doc->h));
			f32 sx2             = floorf(dix + (f32)(doc->sel_x + doc->sel_w) * (diw / (f32)doc->w));
			f32 sy2             = floorf(diy + (f32)(doc->sel_y + doc->sel_h) * (dih / (f32)doc->h));
			doc->sel_drag_edges = hover_edges;
			doc->sel_orig_x0    = doc->sel_x;
			doc->sel_orig_y0    = doc->sel_y;
			doc->sel_orig_x1    = doc->sel_x + doc->sel_w;
			doc->sel_orig_y1    = doc->sel_y + doc->sel_h;
			doc->sel_drag_off_x = (hover_edges & IMAGE_EDGE_LEFT) ? (sx1 - mx) : ((hover_edges & IMAGE_EDGE_RIGHT) ? (sx2 - mx) : 0.0f);
			doc->sel_drag_off_y = (hover_edges & IMAGE_EDGE_TOP) ? (sy1 - my) : ((hover_edges & IMAGE_EDGE_BOTTOM) ? (sy2 - my) : 0.0f);
			doc->status[0]      = '\0';
		}
		else {
			f32 px = (mx - ix) / doc->zoom;
			f32 py = (my - iy) / doc->zoom;
			if (px < 0.0f) {
				px = 0.0f;
			}
			else if (px > (f32)doc->w) {
				px = (f32)doc->w;
			}
			if (py < 0.0f) {
				py = 0.0f;
			}
			else if (py > (f32)doc->h) {
				py = (f32)doc->h;
			}
			doc->selecting      = true;
			doc->sel_drag_edges = 0;
			doc->sel_start_x    = px;
			doc->sel_start_y    = py;
			doc->sel_x          = (i32)roundf(px);
			doc->sel_y          = (i32)roundf(py);
			doc->sel_w          = 0;
			doc->sel_h          = 0;
			doc->has_sel        = false;
			doc->status[0]      = '\0';
		}
	}
	if (doc->sel_drag_edges != 0) {
		if (g_ui->input_down) {
			i32 x0 = doc->sel_orig_x0;
			i32 y0 = doc->sel_orig_y0;
			i32 x1 = doc->sel_orig_x1;
			i32 y1 = doc->sel_orig_y1;
			if (doc->sel_drag_edges & IMAGE_EDGE_LEFT) {
				i32 px = (i32)roundf(((mx + doc->sel_drag_off_x) - dix) / (diw / (f32)doc->w));
				if (px < 0) {
					px = 0;
				}
				else if (px > x1 - 1) {
					px = x1 - 1;
				}
				x0 = px;
			}
			if (doc->sel_drag_edges & IMAGE_EDGE_RIGHT) {
				i32 px = (i32)roundf(((mx + doc->sel_drag_off_x) - dix) / (diw / (f32)doc->w));
				if (px < x0 + 1) {
					px = x0 + 1;
				}
				else if (px > doc->w) {
					px = doc->w;
				}
				x1 = px;
			}
			if (doc->sel_drag_edges & IMAGE_EDGE_TOP) {
				i32 py = (i32)roundf(((my + doc->sel_drag_off_y) - diy) / (dih / (f32)doc->h));
				if (py < 0) {
					py = 0;
				}
				else if (py > y1 - 1) {
					py = y1 - 1;
				}
				y0 = py;
			}
			if (doc->sel_drag_edges & IMAGE_EDGE_BOTTOM) {
				i32 py = (i32)roundf(((my + doc->sel_drag_off_y) - diy) / (dih / (f32)doc->h));
				if (py < y0 + 1) {
					py = y0 + 1;
				}
				else if (py > doc->h) {
					py = doc->h;
				}
				y1 = py;
			}
			doc->sel_x   = x0;
			doc->sel_y   = y0;
			doc->sel_w   = x1 - x0;
			doc->sel_h   = y1 - y0;
			doc->has_sel = doc->sel_w > 0 && doc->sel_h > 0;
		}
		else {
			doc->sel_drag_edges = 0;
		}
	}
	if (doc->selecting) {
		if (g_ui->input_down) {
			f32 px = (mx - ix) / doc->zoom;
			f32 py = (my - iy) / doc->zoom;
			if (px < 0.0f) {
				px = 0.0f;
			}
			else if (px > (f32)doc->w) {
				px = (f32)doc->w;
			}
			if (py < 0.0f) {
				py = 0.0f;
			}
			else if (py > (f32)doc->h) {
				py = (f32)doc->h;
			}
			f32 x0  = doc->sel_start_x < px ? doc->sel_start_x : px;
			f32 y0  = doc->sel_start_y < py ? doc->sel_start_y : py;
			f32 x1  = doc->sel_start_x > px ? doc->sel_start_x : px;
			f32 y1  = doc->sel_start_y > py ? doc->sel_start_y : py;
			i32 ix0 = (i32)roundf(x0);
			i32 iy0 = (i32)roundf(y0);
			i32 ix1 = (i32)roundf(x1);
			i32 iy1 = (i32)roundf(y1);
			if (ix0 < 0) {
				ix0 = 0;
			}
			if (iy0 < 0) {
				iy0 = 0;
			}
			if (ix1 > doc->w) {
				ix1 = doc->w;
			}
			if (iy1 > doc->h) {
				iy1 = doc->h;
			}
			doc->sel_x   = ix0;
			doc->sel_y   = iy0;
			doc->sel_w   = ix1 - ix0;
			doc->sel_h   = iy1 - iy0;
			doc->has_sel = doc->sel_w > 0 && doc->sel_h > 0;
		}
		else {
			doc->selecting = false;
		}
	}

	i32 active_edges = doc->sel_drag_edges != 0 ? doc->sel_drag_edges : hover_edges;
	if (pad_resize_hover) {
		image_cursor = IRON_CURSOR_ARROW;
	}
	else if (active_edges != 0) {
		bool horiz = (active_edges & (IMAGE_EDGE_LEFT | IMAGE_EDGE_RIGHT)) != 0;
		bool vert  = (active_edges & (IMAGE_EDGE_TOP | IMAGE_EDGE_BOTTOM)) != 0;
		image_set_cursor(horiz && vert ? IRON_CURSOR_HAND : (horiz ? IRON_CURSOR_SIZEWE : IRON_CURSOR_SIZENS));
	}
	else {
		image_set_cursor(IRON_CURSOR_ARROW);
	}

	i32  zoom_pct   = (i32)roundf(doc->zoom * 100.0f);
	bool pixel_view = zoom_pct >= 1000;

	// Draw canvas clipped below the top toolbar
	if (w > 0 && (i32)ch > 0) {
		draw_scissor(0, (i32)cy, w, (i32)ch);

		// Subtle frame around the image
		draw_set_color(0xff222222);
		draw_filled_rect(dix - 1.0f, diy - 1.0f, diw + 2.0f, 1.0f);
		draw_filled_rect(dix - 1.0f, diy + dih, diw + 2.0f, 1.0f);
		draw_filled_rect(dix - 1.0f, diy, 1.0f, dih);
		draw_filled_rect(dix + diw, diy, 1.0f, dih);

		if (pixel_view) {
			draw_flush();
			gpu_use_linear_sampling(false);
		}
		draw_set_color(0xffffffff);
		draw_scaled_image(b->image, dix, diy, diw, dih);
		if (pixel_view) {
			draw_flush();
			gpu_use_linear_sampling(true);
		}

		// Pixel grid when zoomed in 1000% or more
		if (pixel_view) {
			f32 stepx = diw / (f32)doc->w;
			f32 stepy = dih / (f32)doc->h;
			f32 gx0   = floorf(dix > 0.0f ? dix : 0.0f);
			f32 gy0   = floorf(diy > cy ? diy : cy);
			f32 gx1   = ceilf(dix + diw < cw ? dix + diw : cw);
			f32 gy1   = ceilf(diy + dih < cy + ch ? diy + dih : cy + ch);
			if (gx1 > gx0 && gy1 > gy0) {
				i32 i0 = (i32)ceilf((gx0 - dix) / stepx);
				i32 i1 = (i32)floorf((gx1 - dix) / stepx);
				i32 j0 = (i32)ceilf((gy0 - diy) / stepy);
				i32 j1 = (i32)floorf((gy1 - diy) / stepy);
				if (i0 < 1) {
					i0 = 1;
				}
				if (i1 > doc->w - 1) {
					i1 = doc->w - 1;
				}
				if (j0 < 1) {
					j0 = 1;
				}
				if (j1 > doc->h - 1) {
					j1 = doc->h - 1;
				}
				draw_set_color(0x66808080);
				for (i32 i = i0; i <= i1; ++i) {
					draw_filled_rect(floorf(dix + (f32)i * stepx), gy0, 1.0f, gy1 - gy0);
				}
				for (i32 j = j0; j <= j1; ++j) {
					draw_filled_rect(gx0, floorf(diy + (f32)j * stepy), gx1 - gx0, 1.0f);
				}
			}
		}

		// Selection rectangle and dimmed outside area
		if (doc->has_sel) {
			f32 sx1 = floorf(dix + (f32)doc->sel_x * (diw / (f32)doc->w));
			f32 sy1 = floorf(diy + (f32)doc->sel_y * (dih / (f32)doc->h));
			f32 sx2 = floorf(dix + (f32)(doc->sel_x + doc->sel_w) * (diw / (f32)doc->w));
			f32 sy2 = floorf(diy + (f32)(doc->sel_y + doc->sel_h) * (dih / (f32)doc->h));
			if (sx2 <= sx1) {
				sx2 = sx1 + 1.0f;
			}
			if (sy2 <= sy1) {
				sy2 = sy1 + 1.0f;
			}
			f32 sw = sx2 - sx1;
			f32 sh = sy2 - sy1;

			draw_set_color(0x88000000);
			if (sy1 > diy) {
				draw_filled_rect(dix, diy, diw, sy1 - diy);
			}
			if (sy2 < diy + dih) {
				draw_filled_rect(dix, sy2, diw, (diy + dih) - sy2);
			}
			if (sx1 > dix) {
				draw_filled_rect(dix, sy1, sx1 - dix, sh);
			}
			if (sx2 < dix + diw) {
				draw_filled_rect(sx2, sy1, (dix + diw) - sx2, sh);
			}

			// Dark outer outline + white inner outline for visibility on light and dark images
			draw_set_color(0xaa000000);
			draw_filled_rect(sx1 - 1.0f, sy1 - 1.0f, sw + 2.0f, 1.0f);
			draw_filled_rect(sx1 - 1.0f, sy2, sw + 2.0f, 1.0f);
			draw_filled_rect(sx1 - 1.0f, sy1, 1.0f, sh);
			draw_filled_rect(sx2, sy1, 1.0f, sh);

			f32 lw = sw >= 2.0f && (active_edges & IMAGE_EDGE_LEFT) ? 2.0f : 1.0f;
			f32 rw = sw >= 2.0f && (active_edges & IMAGE_EDGE_RIGHT) ? 2.0f : 1.0f;
			f32 th = sh >= 2.0f && (active_edges & IMAGE_EDGE_TOP) ? 2.0f : 1.0f;
			f32 bh = sh >= 2.0f && (active_edges & IMAGE_EDGE_BOTTOM) ? 2.0f : 1.0f;
			draw_set_color(0xffffffff);
			draw_filled_rect(sx1, sy1, sw, th);
			draw_filled_rect(sx1, sy2 - bh, sw, bh);
			draw_filled_rect(sx1, sy1, lw, sh);
			draw_filled_rect(sx2 - rw, sy1, rw, sh);
		}

		draw_scissor(0, 0, w, h);
	}

	// Top toolbar with text buttons
	draw_set_color(g_theme->WINDOW_BG_COL);
	draw_filled_rect(0, 0, (f32)w, bar_h);
	draw_set_color(g_theme->BUTTON_COL);
	draw_filled_rect(0, bar_h - 1.0f, (f32)w, 1.0f);

	f32 _x                  = g_ui->_x;
	f32 _y                  = g_ui->_y;
	i32 _w                  = g_ui->_w;
	i32 _FILL_BUTTON_BG     = g_theme->FILL_BUTTON_BG;
	i32 _HIGHLIGHT_COL      = g_theme->HIGHLIGHT_COL;
	g_theme->FILL_BUTTON_BG = false;
	g_theme->HIGHLIGHT_COL  = g_theme->HOVER_COL;
	pad_fade_begin();

	g_ui->_x = UI_ELEMENT_OFFSET();
	g_ui->_y = UI_ELEMENT_OFFSET();

	bool do_crop      = image_tool_button("Crop", doc->has_sel);
	bool do_trim      = image_tool_button("Trim", true);
	bool do_save      = image_tool_button("Save", true);
	bool do_save_copy = image_tool_button("Save Copy", true);
	bool do_save_jpg  = image_tool_button("Save JPG", true);

	// Right-aligned info: status (if recently saved), dimensions, selection size, zoom
	f32 rem_w = (f32)w - g_ui->_x - UI_ELEMENT_OFFSET();
	if (rem_w > 40.0f * UI_SCALE()) {
		g_ui->_w      = (i32)rem_w;
		bool  has_msg = doc->status[0] != '\0' && (iron_time() - doc->status_time) < 3.0;
		char *info    = NULL;
		if (has_msg) {
			info = string_tmp("%s   %d x %d   %d%%", doc->status, doc->w, doc->h, zoom_pct);
		}
		else if (doc->has_sel) {
			info = string_tmp("%d x %d (%d x %d)   %d%%", doc->w, doc->h, doc->sel_w, doc->sel_h, zoom_pct);
		}
		else {
			info = string_tmp("%d x %d   %d%%", doc->w, doc->h, zoom_pct);
		}
		i32 _TEXT_COL     = g_theme->TEXT_COL;
		g_theme->TEXT_COL = g_theme->LABEL_COL;
		ui_text(info, UI_ALIGN_RIGHT, 0x00000000);
		g_theme->TEXT_COL = _TEXT_COL;
	}

	pad_fade_end();
	g_theme->FILL_BUTTON_BG = _FILL_BUTTON_BG;
	g_theme->HIGHLIGHT_COL  = _HIGHLIGHT_COL;
	g_ui->_x                = _x;
	g_ui->_y                = _y;
	g_ui->_w                = _w;

	if (do_crop) {
		image_crop(b);
	}
	else if (do_trim) {
		image_trim(b);
	}
	else if (do_save) {
		image_save(b);
	}
	else if (do_save_copy) {
		image_save_copy(b);
	}
	else if (do_save_jpg) {
		image_save_jpg(b);
	}
}
