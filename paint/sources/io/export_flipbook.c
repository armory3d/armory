
#include "../global.h"

// Flipbook texture atlas (.png) exporter
// Always renders evenly-spaced timeline frames using the full path-traced viewport into a square NxN sprite sheet

static bool             flipbook_active              = false;
static char            *flipbook_path                = NULL;
static gpu_texture_t   *flipbook_atlas               = NULL;
static i32              flipbook_cols                = 8;
static i32              flipbook_total               = 64;
static i32              flipbook_size                = 2048;
static i32              flipbook_tile                = 0;
static i32              flipbook_wait                = 0;
static i32              flipbook_saved_frame         = 0;
static bool             flipbook_was_playing         = false;
static bool             flipbook_saved_capturing     = false;
static f32              flipbook_saved_vignette      = 0.0f;
static f32              flipbook_saved_grain         = 0.0f;
static viewport_mode_t  flipbook_saved_viewport_mode = VIEWPORT_MODE_LIT;
static pathtrace_mode_t flipbook_saved_pathtrace     = PATHTRACE_MODE_FAST;
static tool_type_t      flipbook_saved_tool          = TOOL_TYPE_BRUSH;
static bool            *flipbook_saved_vis           = NULL;
static i32              flipbook_saved_vis_count     = 0;

static void export_flipbook_prepare_tile(i32 tile) {
	i32 max_frames = tab_timeline_get_max_frames();
	if (max_frames < 1) {
		max_frames = 1;
	}
	i32 frame = (flipbook_total > 1 && max_frames > 1) ? (i32)((tile * (max_frames - 1) + (flipbook_total - 1) / 2) / (flipbook_total - 1)) : 0;
	tab_timeline_eval_frame(frame, true);
	render_path_raytrace_frame = 0;
	g_context->ddirty          = 2;
	flipbook_wait              = 2;

	console_message_timer = 2.0;
	console_message       = string_copy(string_tmp("%s %d/%d", tr("Exporting flipbook"), tile + 1, flipbook_total));
	console_message_color = 0x00000000;
}

static void export_flipbook_finish(bool save) {
	if (save && flipbook_atlas != NULL && flipbook_path != NULL) {
		buffer_t *pixels = gpu_get_texture_pixels(flipbook_atlas);
		iron_write_png(flipbook_path, pixels, flipbook_size, flipbook_size, 0);
	}

	if (flipbook_atlas != NULL) {
		gpu_delete_texture(flipbook_atlas);
		flipbook_atlas = NULL;
	}

	if (flipbook_saved_vis != NULL) {
		i32 n = g_project->_->paint_objects->length;
		if (n > flipbook_saved_vis_count) {
			n = flipbook_saved_vis_count;
		}
		for (i32 i = 0; i < n; ++i) {
			mesh_object_t *po = g_project->_->paint_objects->buffer[i];
			po->base->visible = flipbook_saved_vis[i];
		}
		free(flipbook_saved_vis);
		flipbook_saved_vis         = NULL;
		flipbook_saved_vis_count   = 0;
		render_path_raytrace_ready = false;
	}

	free(flipbook_path);
	flipbook_path                   = NULL;
	g_context->capturing_screenshot = flipbook_saved_capturing;
	g_config->rp_vignette           = flipbook_saved_vignette;
	g_config->rp_grain              = flipbook_saved_grain;
	g_context->tool                 = flipbook_saved_tool;
	if (g_context->pathtrace_mode != flipbook_saved_pathtrace) {
		g_context->pathtrace_mode        = flipbook_saved_pathtrace;
		render_path_raytrace_ready       = false;
		render_path_raytrace_init_shader = true;
	}
	context_set_viewport_mode(flipbook_saved_viewport_mode);

	tab_timeline_eval_frame(flipbook_saved_frame, false);
	if (flipbook_was_playing) {
		tab_timeline_play();
	}

	render_path_raytrace_frame = 0;
	g_context->ddirty          = 2;
	flipbook_active            = false;
	sys_remove_update(export_flipbook_update);

	if (save) {
		console_info(tr("Flipbook exported"));
	}
}

void export_flipbook_update(void *_) {
	if (!flipbook_active) {
		sys_remove_update(export_flipbook_update);
		return;
	}

	iron_delay_idle_sleep();
	g_context->capturing_screenshot = true;

	if (flipbook_wait > 0) {
		flipbook_wait--;
		return;
	}
	if (render_path_base_path_trace_converging()) {
		return;
	}

	render_target_t *rt  = any_map_get(render_path_render_targets, "last");
	gpu_texture_t   *tex = rt != NULL ? rt->_image : NULL;
	if (tex == NULL || flipbook_atlas == NULL) {
		export_flipbook_finish(false);
		console_error(tr("Failed to capture flipbook"));
		return;
	}

	// Centered square crop from viewport rendered into the tile slot
	f32 size = (f32)(tex->width < tex->height ? tex->width : tex->height);
	f32 sx   = ((f32)tex->width - size) * 0.5f;
	f32 sy   = ((f32)tex->height - size) * 0.5f;
	i32 col  = flipbook_tile % flipbook_cols;
	i32 row  = flipbook_tile / flipbook_cols;
	f32 x0   = (f32)(col * flipbook_size / flipbook_cols);
	f32 y0   = (f32)(row * flipbook_size / flipbook_cols);
	f32 x1   = (f32)((col + 1) * flipbook_size / flipbook_cols);
	f32 y1   = (f32)((row + 1) * flipbook_size / flipbook_cols);

	draw_begin(flipbook_atlas, flipbook_tile == 0, 0x00000000);
	draw_set_color(0xffffffff);
	draw_scaled_sub_image(tex, sx, sy, size, size, x0, y0, x1 - x0, y1 - y0);
	draw_end();

	flipbook_tile++;
	if (flipbook_tile < flipbook_total) {
		export_flipbook_prepare_tile(flipbook_tile);
	}
	else {
		export_flipbook_finish(true);
	}
}

void export_flipbook_run(char *path, mesh_object_t_array_t *paint_objects) {
	if (flipbook_active) {
		return;
	}
	if (!gpu_raytrace_supported()) {
		console_error(tr("Raytracing not supported"));
		return;
	}

	if (!ends_with(path, ".png")) {
		path = string_tmp("%s.png", path);
	}
	size_t plen   = strlen(path);
	flipbook_path = malloc(plen + 1);
	memcpy(flipbook_path, path, plen + 1);

	static const i32 grid_opts[3] = {4, 8, 16};
	static const i32 res_opts[4]  = {1024, 2048, 4096, 8192};
	i32              gi           = g_context->export_flipbook_grid;
	i32              ri           = g_context->export_flipbook_res;
	if (gi < 0 || gi > 2) {
		gi = 1;
	}
	if (ri < 0 || ri > 3) {
		ri = 1;
	}
	flipbook_cols  = grid_opts[gi];
	flipbook_total = flipbook_cols * flipbook_cols;
	flipbook_size  = res_opts[ri];
	flipbook_tile  = 0;

	flipbook_atlas = gpu_create_render_target(flipbook_size, flipbook_size, GPU_TEXTURE_FORMAT_RGBA32);
	if (flipbook_atlas == NULL) {
		free(flipbook_path);
		flipbook_path = NULL;
		console_error(tr("Failed to allocate flipbook texture"));
		return;
	}

	// Isolate selected object(s) if not exporting the whole scene
	bool export_all = (paint_objects == NULL || paint_objects == g_project->_->paint_objects);
	if (!export_all && g_project->_->paint_objects->length > 0) {
		i32 n                    = g_project->_->paint_objects->length;
		flipbook_saved_vis       = malloc((size_t)n * sizeof(bool));
		flipbook_saved_vis_count = n;
		for (i32 i = 0; i < n; ++i) {
			mesh_object_t *po     = g_project->_->paint_objects->buffer[i];
			flipbook_saved_vis[i] = po->base->visible;
			bool keep             = false;
			for (i32 j = 0; j < paint_objects->length; ++j) {
				if (paint_objects->buffer[j] == po) {
					keep = true;
					break;
				}
			}
			po->base->visible = keep;
		}
		render_path_raytrace_ready = false;
	}

	flipbook_saved_frame            = tab_timeline_selected_frame;
	flipbook_was_playing            = tab_timeline_playing;
	tab_timeline_playing            = false;
	flipbook_saved_capturing        = g_context->capturing_screenshot;
	g_context->capturing_screenshot = true;
	flipbook_saved_vignette         = g_config->rp_vignette;
	flipbook_saved_grain            = g_config->rp_grain;
	g_config->rp_vignette           = 0.0f;
	g_config->rp_grain              = 0.0f;
	flipbook_saved_viewport_mode    = g_context->viewport_mode;
	flipbook_saved_pathtrace        = g_context->pathtrace_mode;
	flipbook_saved_tool             = g_context->tool;
	if (g_context->tool == TOOL_TYPE_BAKE || g_context->tool == TOOL_TYPE_COLORID) {
		g_context->tool = TOOL_TYPE_BRUSH;
	}
	if (g_context->pathtrace_mode != PATHTRACE_MODE_FULL) {
		g_context->pathtrace_mode        = PATHTRACE_MODE_FULL;
		render_path_raytrace_ready       = false;
		render_path_raytrace_init_shader = true;
	}
	context_set_viewport_mode(VIEWPORT_MODE_PATH_TRACE);

	flipbook_active = true;
	export_flipbook_prepare_tile(0);
	sys_notify_on_update(export_flipbook_update, NULL);
}
