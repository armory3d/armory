
#include "../global.h"

#define TAB_TIMELINE_CAMERA -1

typedef struct {
	i32            frame;
	i32            layer_index;
	slot_layer_t  *layer;
	gpu_texture_t *texpaint;
	gpu_texture_t *texpaint_nor;
	gpu_texture_t *texpaint_pack;
	gpu_texture_t *texpaint_sculpt;
	f32_array_t   *path_points;
	f32_array_t   *path_points_world;
	f32_array_t   *path_points_camera;
	i32_array_t   *path_points_parent;
	bool           tween;
	bool           scripted; // Written by a script, kept until the key is loaded
} tab_timeline_keyframe_t;

typedef struct {
	i32            frame;
	i32            mesh_index;
	stage_t       *stage;
	mesh_object_t *mesh;
	mat4_t         transform;
	bool           tween;
	bool           scripted; // Written by a script, kept until the key is loaded
} tab_timeline_mesh_keyframe_t;

i32        tab_timeline_selected_frame  = 0;
i32        tab_timeline_selected_row    = 0;
bool       tab_timeline_playing         = false;
f64        tab_timeline_play_time       = 0.0;
static f64 tab_timeline_play_time_last  = 0.0;
static f64 tab_timeline_play_frame_last = 0.0;
i32        tab_timeline_scroll          = 0;
bool       tab_timeline_scrolling       = false;
f32        tab_timeline_scroll_drag_x   = 0.0f;
i32        tab_timeline_scroll_drag_v   = 0;

static i32          tab_timeline_frame_rate = 24;
static any_array_t *tab_timeline_keyframes  = NULL;
static i32          tab_timeline_last_frame = 0;

static any_array_t *tab_timeline_mesh_keyframes      = NULL;
bool                tab_timeline_capturing           = false;
static bool         tab_timeline_capture_all         = false;
static i32          tab_timeline_capture_frame       = 0;
static i32          tab_timeline_capture_total       = 0;
static i32          tab_timeline_capture_stage_index = 0;
static stage_t     *tab_timeline_capture_prev_stage  = NULL;
static bool         tab_timeline_capture_camera      = false;
static mat4_t       tab_timeline_capture_view;
static bool         tab_timeline_capture_compass = false;

static i32 tab_timeline_pending_from           = -1;
static i32 tab_timeline_pending_to             = -1;
static i32 tab_timeline_pending_kf_frame       = -1;
static i32 tab_timeline_pending_kf_layer       = -1;
static i32 tab_timeline_pending_rm_frame       = -1;
static i32 tab_timeline_pending_rm_layer       = -1;
static i32 tab_timeline_pending_mesh_add_frame = -1;
static i32 tab_timeline_pending_mesh_add_index = -1;
static i32 tab_timeline_pending_mesh_rm_frame  = -1;
static i32 tab_timeline_pending_mesh_rm_index  = -1;

static f64 tab_timeline_last_click_time  = 0.0;
static i32 tab_timeline_last_click_frame = -1;
static i32 tab_timeline_last_click_row   = -1;
static i32 tab_timeline_pressed_id       = -1;

static gpu_pipeline_t *tab_timeline_tween_pipe        = NULL;
static gpu_pipeline_t *tab_timeline_tween_pipe_sculpt = NULL;
static i32             tab_timeline_tween_tex0        = 0;
static i32             tab_timeline_tween_tex1        = 0;
static i32             tab_timeline_tween_factor      = 0;

static bool tab_timeline_stage_edit_init = false;

static stage_t *tab_timeline_edit_stage     = NULL;
static f64      tab_timeline_nested_frame   = 0.0f;
static bool     tab_timeline_nested_enabled = true;
static stage_t *tab_timeline_root_stage     = NULL;

static bool tab_timeline_mesh_in_edit(i32 mi) {
	return tab_timeline_edit_stage == NULL ||
	       (mi >= 0 && string_array_index_of(tab_timeline_edit_stage->objects, g_project->_->paint_objects->buffer[mi]->base->name) >= 0);
}

static stage_t *tab_timeline_get_root_stage() {
	if (tab_timeline_root_stage == NULL) {
		stage_t *s              = tab_stages_get_stage();
		tab_timeline_root_stage = s->nested_mesh == NULL ? s : NULL;
	}
	return tab_timeline_root_stage;
}

static stage_t *tab_timeline_key_stage(i32 mi) {
	return mi == TAB_TIMELINE_CAMERA ? tab_timeline_get_root_stage() : tab_timeline_edit_stage;
}

static char *tab_timeline_mesh_name(i32 mi) {
	return mi == TAB_TIMELINE_CAMERA ? scene_camera->base->name : g_project->_->paint_objects->buffer[mi]->base->name;
}

static bool tab_timeline_camera_editor_enabled = false;
static bool tab_timeline_camera_player_enabled = true;

static bool *tab_timeline_camera_enabled_handle() {
	return base_player ? &tab_timeline_camera_player_enabled : &tab_timeline_camera_editor_enabled;
}

static bool tab_timeline_camera_enabled() {
	return *tab_timeline_camera_enabled_handle();
}

static bool tab_timeline_clip_matches(stage_t *stage, mesh_object_t *mesh) {
	if (stage->nested_mesh == NULL)
		return false;
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *source = g_project->_->paint_objects->buffer[i];
		if (string_array_index_of(stage->objects, source->base->name) >= 0)
			return source->data == mesh->data;
	}
	return false;
}

static bool tab_timeline_is_clip_instance(i32 mi) {
	if (mi < 0) {
		return false;
	}
	mesh_object_t *mesh = g_project->_->paint_objects->buffer[mi];
	for (i32 si = 0; si < g_project->stages->length; ++si) {
		if (tab_timeline_clip_matches(g_project->stages->buffer[si], mesh)) {
			return true;
		}
	}
	return false;
}

typedef struct {
	mesh_object_t *mesh;
	mat4_t         delta;      // Clip animation applied on top of base
	mat4_t         base;       // Transform without delta
	mat4_t         applied;    // Local transform last written, base is recomputed once it changes
	bool           clip_range; // Plays clip_start..clip_end from clip_offset (script_clip_play), else the whole clip in sync
	i32            clip_start;
	i32            clip_end;
	f64            clip_offset; // Nested frame the range started at
	bool           clip_held;   // Stays at clip_hold (script_clip_set_frame)
	i32            clip_hold;
} tab_timeline_instance_t;

static any_array_t *tab_timeline_instances = NULL;

static tab_timeline_instance_t *tab_timeline_instance_of(mesh_object_t *mesh) {
	if (tab_timeline_instances == NULL)
		tab_timeline_instances = any_array_create_from_raw((void *[]){}, 0);
	for (i32 i = 0; i < tab_timeline_instances->length; ++i) {
		tab_timeline_instance_t *instance = tab_timeline_instances->buffer[i];
		if (instance->mesh == mesh)
			return instance;
	}
	tab_timeline_instance_t *instance = calloc(1, sizeof(tab_timeline_instance_t));
	instance->mesh                    = mesh;
	instance->delta                   = mat4_identity();
	any_array_push(tab_timeline_instances, instance);
	return instance;
}

static tab_timeline_instance_t *tab_timeline_instance(i32 mi) {
	return tab_timeline_instance_of(g_project->_->paint_objects->buffer[mi]);
}

static stage_t *tab_timeline_clip_of(mesh_object_t *mesh) {
	for (i32 si = 0; si < g_project->stages->length; ++si) {
		if (tab_timeline_clip_matches(g_project->stages->buffer[si], mesh))
			return g_project->stages->buffer[si];
	}
	return NULL;
}

// A mesh clip spans its keys
static i32 tab_timeline_clip_length(stage_t *stage) {
	i32 length = 0;
	if (stage != NULL && tab_timeline_mesh_keyframes != NULL) {
		for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; ++i) {
			tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
			if (kf->stage == stage && kf->frame + 1 > length)
				length = kf->frame + 1;
		}
	}
	return length;
}

// Each object plays its mesh clip on its own clock, by default the whole clip in sync with the timeline
static f64 tab_timeline_clip_frame(mesh_object_t *mesh, i32 length) {
	if (tab_timeline_edit_stage != NULL || length <= 0)
		return tab_timeline_nested_frame; // The timeline shows the edited clip
	tab_timeline_instance_t *instance = tab_timeline_instance_of(mesh);
	if (instance->clip_held)
		return instance->clip_hold;
	if (!instance->clip_range)
		return fmod(tab_timeline_nested_frame, (f64)length);
	i32 start = instance->clip_start < length ? instance->clip_start : length - 1;
	i32 end   = instance->clip_end > start && instance->clip_end <= length ? instance->clip_end : length;
	if (tab_timeline_nested_frame < instance->clip_offset) // Playback restarted
		instance->clip_offset = tab_timeline_nested_frame;
	return start + fmod(tab_timeline_nested_frame - instance->clip_offset, (f64)(end - start));
}

static mat4_t tab_timeline_nested_transform(i32 mi) {
	mat4_t result = mat4_identity();
	if (!tab_timeline_nested_enabled || tab_timeline_edit_stage != NULL || mi < 0) {
		return result;
	}
	mesh_object_t *mesh = g_project->_->paint_objects->buffer[mi];
	for (i32 si = 0; si < g_project->stages->length; ++si) {
		stage_t *stage = g_project->stages->buffer[si];
		if (!tab_timeline_clip_matches(stage, mesh)) {
			continue;
		}
		f32                           frame = (f32)tab_timeline_clip_frame(mesh, tab_timeline_clip_length(stage));
		tab_timeline_mesh_keyframe_t *prev  = NULL;
		tab_timeline_mesh_keyframe_t *next  = NULL;
		for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; ++i) {
			tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
			if (kf->stage != stage)
				continue;
			if (kf->frame <= frame && (prev == NULL || kf->frame > prev->frame))
				prev = kf;
			if (kf->frame > frame && (next == NULL || kf->frame < next->frame))
				next = kf;
		}
		if (prev != NULL && next != NULL && next->tween)
			result = mat4_tween(prev->transform, next->transform, (frame - prev->frame) / (next->frame - prev->frame));
		else if (prev != NULL)
			result = prev->transform;
		else if (next != NULL)
			result = next->transform; // Hold the first key
		break;
	}
	return result;
}

static mat4_t tab_timeline_capture_mesh(i32 mi) {
	if (mi < 0) {
		return scene_camera->base->transform->local;
	}
	transform_t             *t        = g_project->_->paint_objects->buffer[mi]->base->transform;
	tab_timeline_instance_t *instance = tab_timeline_instance(mi);
	if (memcmp(&t->local, &instance->applied, sizeof(mat4_t)) != 0) {
		instance->base    = mat4_mult_mat(mat4_inv(instance->delta), t->local);
		instance->applied = t->local;
	}
	return instance->base;
}

static void tab_timeline_copy_tex(gpu_texture_t *dst, gpu_texture_t *src) {
	draw_begin(dst, true, 0x00000000);
	draw_set_pipeline(pipes_copy);
	draw_scaled_image(src, 0, 0, dst->width, dst->height);
	draw_set_pipeline(NULL);
	draw_end();
}

// Sculpt textures hold one texel per welded vertex, so only same-sized textures map
static bool tab_timeline_sculpt_matches(gpu_texture_t *a, gpu_texture_t *b) {
	return a != NULL && b != NULL && a->width == b->width && a->height == b->height;
}

static void tab_timeline_copy_sculpt(gpu_texture_t *dst, gpu_texture_t *src) {
	draw_begin(dst, false, 0);
	draw_set_pipeline(pipes_copy128);
	draw_image(src, 0, 0);
	draw_set_pipeline(NULL);
	draw_end();
}

static void tab_timeline_save_sculpt(gpu_texture_t **dst, slot_layer_t *l) {
	if (l->texpaint_sculpt == NULL) {
		return;
	}
	if (!tab_timeline_sculpt_matches(*dst, l->texpaint_sculpt)) {
		if (*dst != NULL) {
			gpu_delete_texture(*dst);
		}
		*dst = gpu_create_render_target(l->texpaint_sculpt->width, l->texpaint_sculpt->height, GPU_TEXTURE_FORMAT_RGBA128);
	}
	tab_timeline_copy_sculpt(*dst, l->texpaint_sculpt);
}

static void tab_timeline_load_sculpt(slot_layer_t *l, gpu_texture_t *src) {
	if (tab_timeline_sculpt_matches(l->texpaint_sculpt, src)) {
		tab_timeline_copy_sculpt(l->texpaint_sculpt, src);
	}
}

static void tab_timeline_free_path_array(void *a) {
	if (a != NULL) {
		array_free(a);
		free(a);
	}
}

static void tab_timeline_delete_tex(gpu_texture_t *t) {
	if (t != NULL) {
		gpu_delete_texture(t);
	}
}

static void tab_timeline_free_keyframe(tab_timeline_keyframe_t *kf) {
	tab_timeline_delete_tex(kf->texpaint);
	tab_timeline_delete_tex(kf->texpaint_nor);
	tab_timeline_delete_tex(kf->texpaint_pack);
	tab_timeline_delete_tex(kf->texpaint_sculpt);
	tab_timeline_free_path_array(kf->path_points);
	tab_timeline_free_path_array(kf->path_points_world);
	tab_timeline_free_path_array(kf->path_points_camera);
	tab_timeline_free_path_array(kf->path_points_parent);
	free(kf);
}

static void tab_timeline_copy_path_points_from_layer(slot_layer_t *l, f32_array_t **pp, f32_array_t **ppw, f32_array_t **ppc, i32_array_t **ppp) {
	f32_array_t *old_pp  = *pp;
	f32_array_t *old_ppw = *ppw;
	f32_array_t *old_ppc = *ppc;
	i32_array_t *old_ppp = *ppp;
	*pp                  = l->path_points != NULL ? f32_array_create_from_array(l->path_points) : NULL;
	*ppw                 = l->path_points_world != NULL ? f32_array_create_from_array(l->path_points_world) : NULL;
	*ppc                 = l->path_points_camera != NULL ? f32_array_create_from_array(l->path_points_camera) : NULL;
	*ppp                 = l->path_points_parent != NULL ? i32_array_create_from_array(l->path_points_parent) : NULL;
	tab_timeline_free_path_array(old_pp);
	tab_timeline_free_path_array(old_ppw);
	tab_timeline_free_path_array(old_ppc);
	tab_timeline_free_path_array(old_ppp);
}

static void tab_timeline_copy_path_points_to_layer(slot_layer_t *l, f32_array_t *pp, f32_array_t *ppw, f32_array_t *ppc, i32_array_t *ppp) {
	f32_array_t *old_pp   = l->path_points;
	f32_array_t *old_ppw  = l->path_points_world;
	f32_array_t *old_ppc  = l->path_points_camera;
	i32_array_t *old_ppp  = l->path_points_parent;
	l->path_points        = pp != NULL ? f32_array_create_from_array(pp) : NULL;
	l->path_points_world  = ppw != NULL ? f32_array_create_from_array(ppw) : NULL;
	l->path_points_camera = ppc != NULL ? f32_array_create_from_array(ppc) : NULL;
	l->path_points_parent = ppp != NULL ? i32_array_create_from_array(ppp) : NULL;
	tab_timeline_free_path_array(old_pp);
	tab_timeline_free_path_array(old_ppw);
	tab_timeline_free_path_array(old_ppc);
	tab_timeline_free_path_array(old_ppp);
}

static gpu_texture_format_t tab_timeline_tex_format() {
	return base_bits == TEXTURE_BITS_BITS8 ? GPU_TEXTURE_FORMAT_RGBA32 : GPU_TEXTURE_FORMAT_RGBA64;
}

static i32 tab_timeline_find_keyframe(i32 frame, i32 layer_index) {
	for (i32 i = 0; i < tab_timeline_keyframes->length; i++) {
		tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[i];
		if (kf->frame == frame && kf->layer_index == layer_index) {
			return i;
		}
	}
	return -1;
}

static i32 tab_timeline_find_active_keyframe(i32 frame, i32 layer_index) {
	i32 best       = -1;
	i32 best_frame = -1;
	for (i32 i = 0; i < tab_timeline_keyframes->length; i++) {
		tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[i];
		if (kf->layer_index == layer_index && kf->frame <= frame && kf->frame > best_frame) {
			best_frame = kf->frame;
			best       = i;
		}
	}
	return best;
}

static i32 tab_timeline_find_next_keyframe(i32 frame, i32 layer_index) {
	i32 best       = -1;
	i32 best_frame = INT_MAX;
	for (i32 i = 0; i < tab_timeline_keyframes->length; i++) {
		tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[i];
		if (kf->layer_index == layer_index && kf->frame > frame && kf->frame < best_frame) {
			best_frame = kf->frame;
			best       = i;
		}
	}
	return best;
}

static i32 tab_timeline_find_shown_keyframe(i32 frame, i32 layer_index) {
	i32 kfi = tab_timeline_find_active_keyframe(frame, layer_index);
	return kfi >= 0 ? kfi : tab_timeline_find_next_keyframe(frame, layer_index); // Hold the first key
}

static void tab_timeline_init_tween_pipe() {
	if (tab_timeline_tween_pipe != NULL) {
		return;
	}
	tab_timeline_tween_pipe                  = gpu_create_pipeline();
	tab_timeline_tween_pipe->vertex_shader   = sys_get_shader("layer_tween.vert");
	tab_timeline_tween_pipe->fragment_shader = sys_get_shader("layer_tween.frag");
	gpu_vertex_structure_t *vs               = calloc(1, sizeof(gpu_vertex_structure_t));
	gpu_vertex_structure_add(vs, "pos", GPU_VERTEX_DATA_F32_2X);
	tab_timeline_tween_pipe->input_layout = vs;
	gpu_pipeline_compile(tab_timeline_tween_pipe);
	tab_timeline_tween_pipe_sculpt                         = gpu_create_pipeline();
	tab_timeline_tween_pipe_sculpt->vertex_shader          = sys_get_shader("sculpt_tween.vert");
	tab_timeline_tween_pipe_sculpt->fragment_shader        = sys_get_shader("sculpt_tween.frag");
	tab_timeline_tween_pipe_sculpt->input_layout           = vs;
	tab_timeline_tween_pipe_sculpt->color_attachment_count = 1;
	tab_timeline_tween_pipe_sculpt->color_attachment[0]    = GPU_TEXTURE_FORMAT_RGBA128;
	gpu_pipeline_compile(tab_timeline_tween_pipe_sculpt);
	tab_timeline_tween_tex0   = 0;
	tab_timeline_tween_tex1   = 1;
	pipes_offset              = 0;
	tab_timeline_tween_factor = pipes_get_constant_location("float");
}

static void tab_timeline_tween_tex_pipe(gpu_pipeline_t *pipe, gpu_texture_t *dst, gpu_texture_t *from, gpu_texture_t *to, f32 t) {
	_gpu_begin(dst, NULL, NULL, GPU_CLEAR_NONE, 0, 0.0);
	gpu_set_pipeline(pipe);
	gpu_set_texture(tab_timeline_tween_tex0, from);
	gpu_set_texture(tab_timeline_tween_tex1, to);
	gpu_set_float(tab_timeline_tween_factor, t);
	gpu_set_vertex_buffer(const_data_screen_aligned_vb);
	gpu_set_index_buffer(const_data_screen_aligned_ib);
	gpu_draw();
	gpu_end();
}

static void tab_timeline_tween_tex(gpu_texture_t *dst, gpu_texture_t *from, gpu_texture_t *to, f32 t) {
	tab_timeline_init_tween_pipe();
	tab_timeline_tween_tex_pipe(tab_timeline_tween_pipe, dst, from, to, t);
}

static void tab_timeline_tween_sculpt(gpu_texture_t *dst, gpu_texture_t *from, gpu_texture_t *to, f32 t) {
	tab_timeline_init_tween_pipe();
	tab_timeline_tween_tex_pipe(tab_timeline_tween_pipe_sculpt, dst, from, to, t);
}

static void tab_timeline_layers_dirty() {
	g_context->ddirty = 2;
	if (g_context->rtdirty == 0 || g_context->rtdirty == 3) {
		g_context->rtdirty = 4;
	}
	g_context->layers_preview_dirty = true;
}

static void tab_timeline_save_layer(tab_timeline_keyframe_t *kf, slot_layer_t *l) {
	tab_timeline_copy_tex(kf->texpaint, l->texpaint);
	tab_timeline_copy_tex(kf->texpaint_nor, l->texpaint_nor);
	tab_timeline_copy_tex(kf->texpaint_pack, l->texpaint_pack);
	tab_timeline_save_sculpt(&kf->texpaint_sculpt, l);
	tab_timeline_copy_path_points_from_layer(l, &kf->path_points, &kf->path_points_world, &kf->path_points_camera, &kf->path_points_parent);
}

static void tab_timeline_load_layer(slot_layer_t *l, tab_timeline_keyframe_t *kf) {
	tab_timeline_copy_tex(l->texpaint, kf->texpaint);
	tab_timeline_copy_tex(l->texpaint_nor, kf->texpaint_nor);
	tab_timeline_copy_tex(l->texpaint_pack, kf->texpaint_pack);
	tab_timeline_load_sculpt(l, kf->texpaint_sculpt);
	tab_timeline_copy_path_points_to_layer(l, kf->path_points, kf->path_points_world, kf->path_points_camera, kf->path_points_parent);
}

static void tab_timeline_save_to_keyframes(i32 frame) {
	for (i32 li = 0; li < g_project->_->layers->length; li++) {
		i32 kfi = tab_timeline_find_keyframe(frame, li);
		if (kfi < 0) {
			continue;
		}
		slot_layer_t            *l  = g_project->_->layers->buffer[li];
		tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[kfi];
		if (slot_layer_is_layer(l) && !kf->scripted) {
			tab_timeline_save_layer(kf, l);
		}
	}
}

static void tab_timeline_load_from_keyframes(i32 frame) {
	if (tab_timeline_edit_stage != NULL)
		return;
	bool any = false;
	for (i32 li = 0; li < g_project->_->layers->length; li++) {
		slot_layer_t *l = g_project->_->layers->buffer[li];
		if (!slot_layer_is_layer(l)) {
			continue;
		}
		i32 kfi = tab_timeline_find_shown_keyframe(frame, li);
		if (kfi < 0) {
			continue;
		}
		tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[kfi];
		tab_timeline_load_layer(l, kf);
		kf->scripted = false;
		any          = true;
	}
	if (any) {
		tab_timeline_layers_dirty();
	}
}

static void tab_timeline_tween_from_keyframes(f32 frame_f) {
	if (tab_timeline_edit_stage != NULL)
		return;
	bool any     = false;
	i32  frame_i = (i32)frame_f;
	for (i32 li = 0; li < g_project->_->layers->length; li++) {
		slot_layer_t *l = g_project->_->layers->buffer[li];
		if (!slot_layer_is_layer(l)) {
			continue;
		}
		i32 act_kfi = tab_timeline_find_active_keyframe(frame_i, li);
		i32 nxt_kfi = tab_timeline_find_next_keyframe(frame_i, li);
		if (act_kfi < 0 || nxt_kfi < 0) {
			continue;
		}
		tab_timeline_keyframe_t *act = tab_timeline_keyframes->buffer[act_kfi];
		tab_timeline_keyframe_t *nxt = tab_timeline_keyframes->buffer[nxt_kfi];
		if (!nxt->tween) {
			continue;
		}
		f32 t = (frame_f - (f32)act->frame) / (f32)(nxt->frame - act->frame);
		tab_timeline_tween_tex(l->texpaint, act->texpaint, nxt->texpaint, t);
		tab_timeline_tween_tex(l->texpaint_nor, act->texpaint_nor, nxt->texpaint_nor, t);
		tab_timeline_tween_tex(l->texpaint_pack, act->texpaint_pack, nxt->texpaint_pack, t);
		if (tab_timeline_sculpt_matches(l->texpaint_sculpt, act->texpaint_sculpt) && tab_timeline_sculpt_matches(l->texpaint_sculpt, nxt->texpaint_sculpt)) {
			tab_timeline_tween_sculpt(l->texpaint_sculpt, act->texpaint_sculpt, nxt->texpaint_sculpt, t);
		}
		any = true;
	}
	if (any) {
		tab_timeline_layers_dirty();
	}
}

static i32 tab_timeline_find_mesh_keyframe(i32 frame, i32 mesh_index) {
	for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; i++) {
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
		if (kf->stage == tab_timeline_key_stage(mesh_index) && kf->frame == frame && kf->mesh_index == mesh_index) {
			return i;
		}
	}
	return -1;
}

static i32 tab_timeline_find_active_mesh_keyframe(i32 frame, i32 mesh_index) {
	i32 best       = -1;
	i32 best_frame = -1;
	for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; i++) {
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
		if (kf->stage == tab_timeline_key_stage(mesh_index) && kf->mesh_index == mesh_index && kf->frame <= frame && kf->frame > best_frame) {
			best_frame = kf->frame;
			best       = i;
		}
	}
	return best;
}

static i32 tab_timeline_find_next_mesh_keyframe(i32 frame, i32 mesh_index) {
	i32 best       = -1;
	i32 best_frame = INT_MAX;
	for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; i++) {
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
		if (kf->stage == tab_timeline_key_stage(mesh_index) && kf->mesh_index == mesh_index && kf->frame > frame && kf->frame < best_frame) {
			best_frame = kf->frame;
			best       = i;
		}
	}
	return best;
}

static bool tab_timeline_mesh_keyed(i32 mi) {
	return tab_timeline_find_next_mesh_keyframe(-1, mi) >= 0;
}

static transform_t *tab_timeline_mesh_transform(i32 mi) {
	return mi == TAB_TIMELINE_CAMERA ? scene_camera->base->transform : g_project->_->paint_objects->buffer[mi]->base->transform;
}

// A move over dt seconds gives the collider a velocity, 0 is a jump
static void tab_timeline_sync_mesh_body(i32 mi, f32 dt) {
	if (mi == TAB_TIMELINE_CAMERA) {
		return;
	}
	physics_body_t *body = g_project->_->paint_objects->buffer[mi]->base->_->body;
	if (body == NULL) {
		return;
	}
	physics_body_set_velocity(body->_body, 0.0f, 0.0f, 0.0f);
	physics_body_move(body, dt);
}

// Placed by the simulation, keys do not apply
static bool tab_timeline_mesh_dynamic(i32 mi) {
	if (mi == TAB_TIMELINE_CAMERA) {
		return false;
	}
	physics_body_t *body = g_project->_->paint_objects->buffer[mi]->base->_->body;
	return body != NULL && body->mass > 0.0 && (body->shape == PHYSICS_SHAPE_BOX || body->shape == PHYSICS_SHAPE_SPHERE);
}

static bool tab_timeline_skip_mesh(i32 mi) {
	if (tab_timeline_edit_stage != NULL)
		return !tab_timeline_mesh_in_edit(mi);
	if (mi == TAB_TIMELINE_CAMERA) {
		return !tab_timeline_camera_enabled() || !tab_timeline_mesh_keyed(mi);
	}
	return tab_timeline_mesh_dynamic(mi);
}

static bool tab_timeline_set_mesh_transform(i32 mi, mat4_t mat) {
	if (mi == TAB_TIMELINE_CAMERA) {
		transform_set_matrix(scene_camera->base->transform, mat);
		camera_object_build_mat(scene_camera);
		if (g_context->camera_type == CAMERA_TYPE_ORTHOGRAPHIC) {
			viewport_update_camera_type(g_context->camera_type);
		}
		return false; // Do not rebuild raytrace geometry
	}
	transform_t             *t        = tab_timeline_mesh_transform(mi);
	mat4_t                   before   = t->world_unpack;
	tab_timeline_instance_t *instance = tab_timeline_instance(mi);
	instance->delta                   = tab_timeline_nested_transform(mi);
	transform_set_matrix(t, mat4_mult_mat(instance->delta, mat));
	instance->base    = mat;
	instance->applied = t->local;
	return memcmp(&before, &t->world_unpack, sizeof(mat4_t)) != 0;
}

static bool tab_timeline_mesh_refresh_pending = false;

static bool tab_timeline_posing = false; // The simulation world places the meshes frame by frame

static void tab_timeline_mesh_moved() {
	if (tab_timeline_playing || tab_timeline_posing) {
		tab_timeline_mesh_refresh_pending = true;
		render_path_raytrace_ready        = false;
		return;
	}
	tab_timeline_mesh_refresh_pending = false;
	ops_mesh_transform_changed();
}

static void tab_timeline_save_mesh_to_keyframes(i32 frame) {
	for (i32 mi = TAB_TIMELINE_CAMERA; mi < (i32)g_project->_->paint_objects->length; mi++) {
		if (!tab_timeline_mesh_in_edit(mi) || (mi == TAB_TIMELINE_CAMERA && !tab_timeline_camera_enabled()) || tab_timeline_mesh_dynamic(mi))
			continue;
		i32 kfi = tab_timeline_find_mesh_keyframe(frame, mi);
		if (kfi < 0) {
			continue;
		}
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[kfi];
		if (!kf->scripted) {
			kf->transform = tab_timeline_capture_mesh(mi);
		}
	}
}

static f32 tab_timeline_mesh_last_frame = -10.0f;

static void tab_timeline_load_mesh_keyframes(float frame_f, bool camera_only, f64 nested_frame) {
	if (!camera_only)
		tab_timeline_nested_frame = nested_frame;
	bool any     = false;
	bool moved   = false;
	i32  frame_i = (i32)frame_f;

	// Stepping forward by up to a frame or two moves colliders with a velocity, other jumps place them
	f32 step    = frame_f - tab_timeline_mesh_last_frame;
	f32 move_dt = !camera_only && step > 0.0f && step <= 2.0f ? step / (f32)tab_timeline_get_frame_rate() : 0.0f;
	if (!camera_only) {
		tab_timeline_mesh_last_frame = frame_f;
	}
	for (i32 mi = TAB_TIMELINE_CAMERA; mi < (camera_only ? 0 : (i32)g_project->_->paint_objects->length); mi++) {
		if (!tab_timeline_mesh_in_edit(mi) || tab_timeline_skip_mesh(mi)) {
			continue;
		}
		i32    act_kfi = tab_timeline_find_active_mesh_keyframe(frame_i, mi);
		i32    nxt_kfi = tab_timeline_find_next_mesh_keyframe(frame_i, mi);
		mat4_t mat;
		if (act_kfi >= 0 && nxt_kfi >= 0 && ((tab_timeline_mesh_keyframe_t *)tab_timeline_mesh_keyframes->buffer[nxt_kfi])->tween) {
			tab_timeline_mesh_keyframe_t *act = tab_timeline_mesh_keyframes->buffer[act_kfi];
			tab_timeline_mesh_keyframe_t *nxt = tab_timeline_mesh_keyframes->buffer[nxt_kfi];
			mat                               = mat4_tween(act->transform, nxt->transform, (frame_f - (float)act->frame) / (float)(nxt->frame - act->frame));
		}
		else if (act_kfi >= 0 || nxt_kfi >= 0) {
			tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[act_kfi >= 0 ? act_kfi : nxt_kfi]; // Hold the first key
			mat                              = kf->transform;
			kf->scripted                     = false;
		}
		else if (tab_timeline_is_clip_instance(mi)) {
			// Unkeyed clip instances still play the clip animation on top of their own transform
			if (tab_timeline_set_mesh_transform(mi, tab_timeline_capture_mesh(mi))) {
				moved = true;
			}
			any = true;
			continue;
		}
		else {
			continue; // Meshes without keys are left to scripts and physics
		}
		if (tab_timeline_set_mesh_transform(mi, mat)) {
			moved = true;
		}
		tab_timeline_sync_mesh_body(mi, move_dt);
		any = true;
	}
	if (any) {
		g_context->ddirty = 2;
	}
	if (moved) {
		tab_timeline_mesh_moved();
	}
}

// Places the keyframed meshes and their colliders at a frame, the refresh waits until the world is done
void tab_timeline_pose_meshes(f32 frame) {
	if (tab_timeline_mesh_keyframes == NULL) {
		return;
	}
	tab_timeline_posing = true;
	if (frame > 0.0f && fabsf(tab_timeline_mesh_last_frame - (frame - 1.0f)) > 1e-4f) {
		tab_timeline_mesh_last_frame = -10.0f;
		tab_timeline_load_mesh_keyframes(frame - 1.0f, false, frame - 1.0f);
	}
	tab_timeline_load_mesh_keyframes(frame, false, frame);
	tab_timeline_posing = false;
}

// Meshes moved by hand on a keyed frame keep the move before the simulation world poses them again
void tab_timeline_keep_mesh_edits() {
	if (tab_timeline_mesh_keyframes == NULL || tab_timeline_playing || tab_timeline_pending_to >= 0) {
		return;
	}
	tab_timeline_save_mesh_to_keyframes(tab_timeline_last_frame);
}

// Changes when the keys of a mesh do, in any order
u32 tab_timeline_mesh_keys_hash(i32 mi) {
	u32 sum = 0;
	for (i32 i = 0; tab_timeline_mesh_keyframes != NULL && i < tab_timeline_mesh_keyframes->length; i++) {
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
		if (kf->mesh_index != mi || kf->stage != tab_timeline_key_stage(mi)) {
			continue;
		}
		u32 h = 2166136261u;
		h     = nodes_mesh_hash_bytes(h, &kf->frame, sizeof(i32));
		h     = nodes_mesh_hash_bytes(h, &kf->tween, sizeof(bool));
		h     = nodes_mesh_hash_bytes(h, &kf->transform, sizeof(mat4_t));
		sum += h;
	}
	return sum;
}

static void tab_timeline_load_mesh_from_keyframes(float frame_f) {
	tab_timeline_load_mesh_keyframes(frame_f, false, frame_f);
}

// Poses rigs at the current frame
static void tab_timeline_reskin(f64 nested_frame) {
	tab_timeline_nested_frame = nested_frame;
	rig_set_frame((f32)fmod(nested_frame, tab_timeline_get_max_frames()));
}

i32 tab_timeline_get_frame_rate() {
	return tab_timeline_frame_rate;
}

i32 tab_timeline_get_max_frames() {
	stage_t *stage = tab_stages_get_stage();
	return stage->frame_count > 0 ? stage->frame_count : 200;
}

void tab_timeline_clip_play(mesh_object_t *mesh, i32 start, i32 end) {
	tab_timeline_instance_t *instance = tab_timeline_instance_of(mesh);
	instance->clip_range              = true;
	instance->clip_held               = false;
	instance->clip_start              = start > 0 ? start : 0;
	instance->clip_end                = end;
	instance->clip_offset             = tab_timeline_nested_frame;
}

void tab_timeline_clip_set_frame(mesh_object_t *mesh, i32 frame) {
	tab_timeline_instance_t *instance = tab_timeline_instance_of(mesh);
	instance->clip_held               = true;
	instance->clip_hold               = frame > 0 ? frame : 0;
}

static void tab_timeline_save_current(i32 frame) {
	if (tab_timeline_edit_stage == NULL) {
		tab_timeline_save_to_keyframes(frame);
	}
	tab_timeline_save_mesh_to_keyframes(frame);
}

static void tab_timeline_frame_change_on_next_frame(void *_) {
	if (tab_timeline_pending_to < 0)
		return;
	i32 from                  = tab_timeline_pending_from;
	i32 to                    = tab_timeline_pending_to;
	tab_timeline_pending_from = -1;
	tab_timeline_pending_to   = -1;

	if (!tab_timeline_playing) {
		tab_timeline_save_current(from);
	}
	tab_timeline_load_from_keyframes(to);
	tab_timeline_tween_from_keyframes((f32)to);
	if (!tab_timeline_playing) {
		tab_timeline_load_mesh_from_keyframes((float)to);
	}

	tab_timeline_reskin(to);
}

static void tab_timeline_play_on_next_frame(void *_) {
	if (tab_timeline_playing)
		return;
	tab_timeline_frame_change_on_next_frame(NULL);
	tab_timeline_save_current(tab_timeline_selected_frame);
	tab_timeline_playing   = true;
	tab_timeline_play_time = sys_time() - (f64)tab_timeline_selected_frame / tab_timeline_frame_rate;
}

// Show the current frame again after keys changed, edits on keyed frames are kept
static void tab_timeline_reload_current() {
	if (tab_timeline_playing) {
		return;
	}
	tab_timeline_load_from_keyframes(tab_timeline_last_frame);
	tab_timeline_tween_from_keyframes((f32)tab_timeline_last_frame);
	tab_timeline_load_mesh_from_keyframes((float)tab_timeline_last_frame);
}

static tab_timeline_keyframe_t *tab_timeline_create_keyframe(i32 frame, i32 li) {
	gpu_texture_format_t     fmt = tab_timeline_tex_format();
	i32                      w   = config_get_texture_res_x();
	i32                      h   = config_get_texture_res_y();
	tab_timeline_keyframe_t *kf  = calloc(1, sizeof(tab_timeline_keyframe_t));
	kf->frame                    = frame;
	kf->layer_index              = li;
	kf->tween                    = true;
	kf->layer                    = li < g_project->_->layers->length ? g_project->_->layers->buffer[li] : NULL;
	kf->texpaint                 = gpu_create_render_target(w, h, fmt);
	kf->texpaint_nor             = gpu_create_render_target(w, h, fmt);
	kf->texpaint_pack            = gpu_create_render_target(w, h, fmt);
	return kf;
}

static void tab_timeline_add_keyframe(i32 fr, i32 li, bool scripted) {
	if (fr < 0 || li < 0 || li >= g_project->_->layers->length) {
		return;
	}
	slot_layer_t *l = g_project->_->layers->buffer[li];
	if (!slot_layer_is_layer(l)) {
		return;
	}
	i32                      kfi = tab_timeline_find_keyframe(fr, li);
	tab_timeline_keyframe_t *kf;
	if (kfi < 0) {
		kf = tab_timeline_create_keyframe(fr, li);
		any_array_push(tab_timeline_keyframes, kf);
	}
	else {
		kf = tab_timeline_keyframes->buffer[kfi];
	}
	tab_timeline_save_layer(kf, l);
	kf->scripted = scripted;
}

static void tab_timeline_add_keyframe_on_next_frame(void *_) {
	i32 fr                        = tab_timeline_pending_kf_frame;
	i32 li                        = tab_timeline_pending_kf_layer;
	tab_timeline_pending_kf_frame = -1;
	tab_timeline_pending_kf_layer = -1;
	tab_timeline_add_keyframe(fr, li, false);
}

static void tab_timeline_remove_keyframe_on_next_frame(void *_) {
	i32 fr                        = tab_timeline_pending_rm_frame;
	i32 li                        = tab_timeline_pending_rm_layer;
	tab_timeline_pending_rm_frame = -1;
	tab_timeline_pending_rm_layer = -1;

	i32 kfi = tab_timeline_find_keyframe(fr, li);
	if (kfi < 0) {
		return;
	}
	if (!tab_timeline_playing) {
		tab_timeline_save_current(tab_timeline_last_frame);
	}
	tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[kfi];
	array_remove(tab_timeline_keyframes, kf);
	tab_timeline_free_keyframe(kf);
	tab_timeline_reload_current();
}

static void tab_timeline_add_mesh_keyframe_at(i32 fr, i32 mi, mat4_t transform, bool scripted) {
	if (fr < 0 || mi < TAB_TIMELINE_CAMERA || mi >= (i32)g_project->_->paint_objects->length || !tab_timeline_mesh_in_edit(mi)) {
		return;
	}
	i32                           kfi = tab_timeline_find_mesh_keyframe(fr, mi);
	tab_timeline_mesh_keyframe_t *kf;
	if (kfi < 0) {
		kf             = calloc(1, sizeof(tab_timeline_mesh_keyframe_t));
		kf->frame      = fr;
		kf->mesh_index = mi;
		kf->stage      = tab_timeline_key_stage(mi);
		kf->tween      = true;
		kf->mesh       = mi == TAB_TIMELINE_CAMERA ? NULL : g_project->_->paint_objects->buffer[mi];
		any_array_push(tab_timeline_mesh_keyframes, kf);
	}
	else {
		kf = tab_timeline_mesh_keyframes->buffer[kfi];
	}
	kf->transform = transform;
	kf->scripted  = scripted;
}

static void tab_timeline_add_mesh_keyframe(i32 fr, i32 mi) {
	tab_timeline_add_mesh_keyframe_at(fr, mi, tab_timeline_capture_mesh(mi), false);
}

static void tab_timeline_add_mesh_keyframe_on_next_frame(void *_) {
	i32 fr                              = tab_timeline_pending_mesh_add_frame;
	i32 mi                              = tab_timeline_pending_mesh_add_index;
	tab_timeline_pending_mesh_add_frame = -1;
	tab_timeline_pending_mesh_add_index = -1;
	tab_timeline_add_mesh_keyframe(fr, mi);
}

static void tab_timeline_remove_mesh_keyframe_on_next_frame(void *_) {
	i32 fr                             = tab_timeline_pending_mesh_rm_frame;
	i32 mi                             = tab_timeline_pending_mesh_rm_index;
	tab_timeline_pending_mesh_rm_frame = -1;
	tab_timeline_pending_mesh_rm_index = -1;

	i32 kfi = tab_timeline_find_mesh_keyframe(fr, mi);
	if (kfi < 0) {
		return;
	}
	if (!tab_timeline_playing) {
		tab_timeline_save_current(tab_timeline_last_frame);
	}
	tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[kfi];
	array_remove(tab_timeline_mesh_keyframes, kf);
	free(kf);
	tab_timeline_reload_current();
}

static void tab_timeline_clear_on_next_frame(void *_) {
	if (tab_timeline_edit_stage == NULL) {
		for (i32 i = 0; i < tab_timeline_keyframes->length; ++i) {
			tab_timeline_free_keyframe(tab_timeline_keyframes->buffer[i]);
		}
		tab_timeline_keyframes->length = 0;
		rig_key_clear_all();
	}
	for (i32 i = tab_timeline_mesh_keyframes->length - 1; i >= 0; --i) {
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
		if (tab_timeline_mesh_in_edit(kf->mesh_index) && kf->stage == tab_timeline_key_stage(kf->mesh_index)) {
			array_splice(tab_timeline_mesh_keyframes, i, 1);
			free(kf);
		}
	}
	tab_timeline_selected_frame = 0;
	tab_timeline_last_frame     = 0;
}

typedef struct {
	mesh_object_t *mesh;
	mat4_t         local;
	mat4_t         delta;
} tab_timeline_stash_t;

static any_array_t *tab_timeline_stash = NULL; // Root transforms of the meshes in the edited clip

static void tab_timeline_stash_clip_meshes() {
	if (tab_timeline_stash == NULL)
		tab_timeline_stash = any_array_create_from_raw((void *[]){}, 0);
	for (i32 mi = 0; mi < g_project->_->paint_objects->length; ++mi) {
		if (!tab_timeline_mesh_in_edit(mi))
			continue;
		mesh_object_t        *mesh  = g_project->_->paint_objects->buffer[mi];
		tab_timeline_stash_t *stash = calloc(1, sizeof(tab_timeline_stash_t));
		stash->mesh                 = mesh;
		stash->local                = mesh->base->transform->local;
		stash->delta                = tab_timeline_instance(mi)->delta;
		any_array_push(tab_timeline_stash, stash);
	}
}

static void tab_timeline_restore_stash(bool clear) {
	if (tab_timeline_stash == NULL)
		return;
	bool moved = false;
	for (i32 i = 0; i < tab_timeline_stash->length; ++i) {
		tab_timeline_stash_t *s  = tab_timeline_stash->buffer[i];
		i32                   mi = array_index_of(g_project->_->paint_objects, s->mesh);
		if (mi >= 0) {
			transform_set_matrix(s->mesh->base->transform, s->local);
			tab_timeline_instance_t *instance = tab_timeline_instance(mi);
			instance->delta                   = s->delta;
			memset(&instance->applied, 0, sizeof(mat4_t)); // Recompute base on next capture
			tab_timeline_sync_mesh_body(mi, 0.0f);
			moved = true;
		}
		if (clear)
			free(s);
	}
	if (clear)
		tab_timeline_stash->length = 0;
	if (moved)
		tab_timeline_mesh_moved();
}

// Unkeyed meshes of the edited clip sit at the clip origin
static void tab_timeline_rest_clip_meshes() {
	if (tab_timeline_edit_stage == NULL)
		return;
	for (i32 mi = 0; mi < g_project->_->paint_objects->length; ++mi) {
		if (tab_timeline_mesh_in_edit(mi) && !tab_timeline_mesh_keyed(mi)) {
			tab_timeline_set_mesh_transform(mi, mat4_identity());
			tab_timeline_sync_mesh_body(mi, 0.0f);
		}
	}
	g_context->ddirty = 2;
}

static void tab_timeline_init() {
	if (tab_timeline_keyframes != NULL) {
		return;
	}
	tab_timeline_keyframes      = any_array_create_from_raw((void *[]){}, 0);
	tab_timeline_mesh_keyframes = any_array_create_from_raw((void *[]){}, 0);
}

void tab_timeline_reset() {
	tab_timeline_init();
	for (i32 i = 0; i < tab_timeline_keyframes->length; ++i) {
		tab_timeline_free_keyframe(tab_timeline_keyframes->buffer[i]);
	}
	tab_timeline_keyframes->length = 0;
	for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; ++i) {
		free(tab_timeline_mesh_keyframes->buffer[i]);
	}
	tab_timeline_mesh_keyframes->length = 0;
	if (tab_timeline_instances != NULL) {
		for (i32 i = 0; i < tab_timeline_instances->length; ++i) {
			free(tab_timeline_instances->buffer[i]);
		}
		tab_timeline_instances->length = 0;
	}
	if (tab_timeline_stash != NULL) {
		for (i32 i = 0; i < tab_timeline_stash->length; ++i) {
			free(tab_timeline_stash->buffer[i]);
		}
		tab_timeline_stash->length = 0;
	}

	tab_timeline_camera_editor_enabled = false;
	tab_timeline_camera_player_enabled = true;
	tab_timeline_edit_stage            = NULL;
	tab_timeline_root_stage            = NULL;
	tab_timeline_nested_frame          = 0.0f;
	tab_timeline_nested_enabled        = true;

	tab_timeline_selected_frame = 0;
	tab_timeline_selected_row   = 0;
	tab_timeline_last_frame     = 0;
	tab_timeline_playing        = false;
	tab_timeline_scroll         = 0;
	rig_reset();
}

static void tab_timeline_load_camera(i32 frame) {
	if (tab_timeline_camera_enabled()) {
		tab_timeline_load_mesh_keyframes((f32)frame, true, frame);
	}
}

static void tab_timeline_redraw_status() {
	if (!base_player) {
		ui_dock_redraw(TAB_AREA_STATUS);
	}
}

void tab_timeline_set_stage(stage_t *stage) {
	tab_timeline_init();
	stage_t *next        = stage->nested_mesh != NULL ? stage : NULL;
	bool     root_change = next == NULL && stage != tab_timeline_root_stage;
	if (next == tab_timeline_edit_stage) {
		if (root_change) {
			if (!tab_timeline_playing && tab_timeline_root_stage != NULL)
				tab_timeline_save_current(tab_timeline_last_frame);
			tab_timeline_root_stage = stage;
			i32 max_frames          = stage->frame_count > 0 ? stage->frame_count : 200;
			if (tab_timeline_selected_frame >= max_frames) {
				tab_timeline_selected_frame = max_frames - 1;
				tab_timeline_last_frame     = tab_timeline_selected_frame;
				tab_timeline_pending_from   = -1;
				tab_timeline_pending_to     = -1;
				tab_timeline_play_time      = sys_time() - (f64)tab_timeline_selected_frame / tab_timeline_frame_rate;
				if (!tab_timeline_playing) {
					tab_timeline_load_from_keyframes(tab_timeline_selected_frame);
					tab_timeline_tween_from_keyframes((f32)tab_timeline_selected_frame);
					tab_timeline_load_mesh_from_keyframes((f32)tab_timeline_selected_frame);
					tab_timeline_reskin(tab_timeline_selected_frame);
				}
			}
			else {
				tab_timeline_load_camera(tab_timeline_last_frame);
			}
			tab_timeline_redraw_status();
		}
		return;
	}
	if (!tab_timeline_playing)
		tab_timeline_save_current(tab_timeline_last_frame);
	mat4_t camera        = scene_camera->base->transform->local;
	tab_timeline_playing = false;
	tab_timeline_restore_stash(true);
	tab_timeline_edit_stage     = NULL;
	tab_timeline_nested_enabled = false;
	tab_timeline_load_from_keyframes(0);
	tab_timeline_load_mesh_from_keyframes(0);
	tab_timeline_nested_enabled = true;
	tab_timeline_edit_stage     = next;
	tab_timeline_selected_frame = tab_timeline_last_frame = 0;
	tab_timeline_pending_from = tab_timeline_pending_to = -1;
	tab_timeline_scroll                                 = 0;
	if (next != NULL) {
		tab_timeline_stash_clip_meshes();
		for (i32 mi = 0; mi < g_project->_->paint_objects->length; ++mi) {
			if (!tab_timeline_mesh_in_edit(mi))
				continue;
			tab_timeline_selected_row = g_project->_->layers->length + mi;
			context_select_paint_object(g_project->_->paint_objects->buffer[mi]);
		}
		tab_timeline_rest_clip_meshes();
	}
	tab_timeline_load_mesh_from_keyframes(0);
	tab_timeline_set_mesh_transform(TAB_TIMELINE_CAMERA, camera);
	if (root_change) {
		tab_timeline_root_stage = stage;
		tab_timeline_load_camera(0);
	}
}

static void tab_timeline_apply_stage_on_next_frame(void *stage) {
	if (array_index_of(g_project->stages, stage) < 0)
		return;
	tab_stages_selected = array_index_of(g_project->stages, stage);
	tab_stages_apply(stage);
	ui_dock_redraw(TAB_AREA_SIDEBAR0);
}

static void tab_timeline_open_mesh_on_next_frame(void *mesh_ptr) {
	mesh_object_t *mesh = mesh_ptr;
	if (array_index_of(g_project->_->paint_objects, mesh) < 0)
		return;
	stage_t *clip = NULL;
	for (i32 i = 0; i < g_project->stages->length; ++i) {
		stage_t *s = g_project->stages->buffer[i];
		if (tab_timeline_clip_matches(s, mesh)) {
			clip = s;
			break;
		}
	}
	if (clip == NULL) {
		stage_t *cur          = tab_stages_get_stage();
		clip                  = tab_stages_create_stage(string("%s.mesh", mesh->base->name));
		clip->nested_mesh     = string_copy(mesh->data->name);
		clip->envmap          = cur->envmap != NULL ? string_copy(cur->envmap) : NULL;
		clip->envmap_angle    = cur->envmap_angle;
		clip->envmap_strength = cur->envmap_strength;
		string_array_push(clip->objects, string_copy(mesh->base->name));
		any_array_push(g_project->stages, clip);
	}
	tab_timeline_apply_stage_on_next_frame(clip);
}

void tab_timeline_edit_mesh(mesh_object_t *mesh) {
	sys_notify_on_next_frame(&tab_timeline_open_mesh_on_next_frame, mesh);
	ui_base_show_tab(TAB_TIMELINE);
	if (ui_dock_status_minimized()) {
		ui_base_toggle_browser();
	}
	ui_dock_redraw(TAB_AREA_STATUS);
}

static i32    _tab_timeline_frame = 0;
static mat4_t _tab_timeline_camera;

void tab_timeline_prepare_save() {
	tab_timeline_init();
	_tab_timeline_frame = tab_timeline_last_frame;
	if (!tab_timeline_playing)
		tab_timeline_save_current(_tab_timeline_frame);
	_tab_timeline_camera = scene_camera->base->transform->local;
	// Write the root frame 0 state, frame 0 layer keys are rebuilt from it on load
	stage_t *edit = tab_timeline_edit_stage;
	tab_timeline_restore_stash(false);
	tab_timeline_edit_stage     = NULL;
	tab_timeline_nested_enabled = false;
	tab_timeline_load_from_keyframes(0);
	tab_timeline_load_mesh_from_keyframes(0);
	tab_timeline_nested_enabled = true;
	tab_timeline_edit_stage     = edit;
}

void tab_timeline_finish_save() {
	if (tab_timeline_keyframes == NULL)
		return;
	tab_timeline_load_from_keyframes(_tab_timeline_frame);
	tab_timeline_tween_from_keyframes((f32)_tab_timeline_frame);
	tab_timeline_rest_clip_meshes();
	tab_timeline_load_mesh_from_keyframes((f32)_tab_timeline_frame);
	tab_timeline_set_mesh_transform(TAB_TIMELINE_CAMERA, _tab_timeline_camera);
}

static buffer_t *tab_timeline_encode_tex(gpu_texture_t *t) {
	buffer_t *b = lz4_encode(gpu_get_texture_pixels(t));
	// Drop the readback copy gpu_get_texture_pixels keeps on the texture
	free(t->buffer->buffer);
	free(t->buffer);
	t->buffer = NULL;
	return b;
}

void tab_timeline_export(project_t *raw) {
	raw->timeline_frame_rate = tab_timeline_frame_rate;

	if (tab_timeline_keyframes == NULL) {
		raw->timeline_layers = NULL;
		raw->timeline_meshes = NULL;
		return;
	}

	timeline_layer_keyframe_data_t_array_t *layers = any_array_create_from_raw((void *[]){}, 0);
	for (i32 i = 0; i < tab_timeline_keyframes->length; ++i) {
		tab_timeline_keyframe_t *kf = tab_timeline_keyframes->buffer[i];
		// Frame 0 matches the layer itself, see tab_timeline_prepare_save
		bool                            pixels = kf->frame > 0;
		timeline_layer_keyframe_data_t *d      = calloc(1, sizeof(timeline_layer_keyframe_data_t));
		d->frame                               = kf->frame;
		d->layer_index                         = kf->layer_index;
		d->texpaint                            = pixels ? tab_timeline_encode_tex(kf->texpaint) : NULL;
		d->texpaint_nor                        = pixels ? tab_timeline_encode_tex(kf->texpaint_nor) : NULL;
		d->texpaint_pack                       = pixels ? tab_timeline_encode_tex(kf->texpaint_pack) : NULL;
		d->texpaint_sculpt                     = pixels && kf->texpaint_sculpt != NULL ? tab_timeline_encode_tex(kf->texpaint_sculpt) : NULL;
		d->path_points                         = kf->path_points;
		d->path_points_world                   = kf->path_points_world;
		d->path_points_camera                  = kf->path_points_camera;
		d->path_points_parent                  = kf->path_points_parent;
		d->tween                               = kf->tween;
		any_array_push(layers, d);
	}
	raw->timeline_layers = layers;

	timeline_mesh_keyframe_data_t_array_t *meshes = any_array_create_from_raw((void *[]){}, 0);
	for (i32 i = 0; i < tab_timeline_mesh_keyframes->length; ++i) {
		tab_timeline_mesh_keyframe_t *kf = tab_timeline_mesh_keyframes->buffer[i];
		if (kf->stage != NULL && array_index_of(g_project->stages, kf->stage) < 0)
			continue;
		timeline_mesh_keyframe_data_t *d = calloc(1, sizeof(timeline_mesh_keyframe_data_t));
		d->frame                         = kf->frame;
		d->mesh_index                    = kf->mesh_index;
		d->stage_index                   = kf->stage == NULL ? 0 : array_index_of(g_project->stages, kf->stage) + 1;
		d->transform                     = mat4_to_f32_array(kf->transform);
		d->tween                         = kf->tween;
		any_array_push(meshes, d);
	}
	raw->timeline_meshes = meshes;
}

static void tab_timeline_free_buffer(buffer_t *b) {
	if (b != NULL) {
		array_free(b);
		free(b);
	}
}

void tab_timeline_export_free(project_t *raw) {
	if (raw->timeline_layers != NULL) {
		for (i32 i = 0; i < raw->timeline_layers->length; ++i) {
			timeline_layer_keyframe_data_t *d = raw->timeline_layers->buffer[i];
			tab_timeline_free_buffer(d->texpaint);
			tab_timeline_free_buffer(d->texpaint_nor);
			tab_timeline_free_buffer(d->texpaint_pack);
			tab_timeline_free_buffer(d->texpaint_sculpt);
			free(d);
		}
		array_free(raw->timeline_layers);
		free(raw->timeline_layers);
		raw->timeline_layers = NULL;
	}
	if (raw->timeline_meshes != NULL) {
		for (i32 i = 0; i < raw->timeline_meshes->length; ++i) {
			timeline_mesh_keyframe_data_t *d = raw->timeline_meshes->buffer[i];
			array_free(d->transform);
			free(d->transform);
			free(d);
		}
		array_free(raw->timeline_meshes);
		free(raw->timeline_meshes);
		raw->timeline_meshes = NULL;
	}
}

static gpu_texture_t *tab_timeline_tex_from_buffer(buffer_t *buf, bool is_bgra) {
	gpu_texture_format_t fmt               = tab_timeline_tex_format();
	i32                  w                 = config_get_texture_res_x();
	i32                  h                 = config_get_texture_res_y();
	i32                  bytes_per_channel = base_bits == TEXTURE_BITS_BITS8 ? 1 : 2;
	buffer_t            *pixels            = lz4_decode(buf, w * h * 4 * bytes_per_channel);
	gpu_texture_t       *tmp               = gpu_create_texture_from_bytes_raw(pixels, w, h, fmt);
	array_free(pixels);
	free(pixels);
	gpu_texture_t *rt = gpu_create_render_target(w, h, fmt);
	draw_begin(rt, false, 0);
	draw_set_pipeline(is_bgra ? pipes_copy_bgra : pipes_copy);
	draw_image(tmp, 0, 0);
	draw_set_pipeline(NULL);
	draw_end();
	gpu_delete_texture(tmp);
	return rt;
}

static gpu_texture_t *tab_timeline_sculpt_from_buffer(buffer_t *buf) {
	i32            w      = config_get_texture_res_x();
	i32            h      = config_get_texture_res_y();
	buffer_t      *pixels = lz4_decode(buf, w * h * 4 * 4);
	gpu_texture_t *tmp    = gpu_create_texture_from_bytes_raw(pixels, w, h, GPU_TEXTURE_FORMAT_RGBA128);
	array_free(pixels);
	free(pixels);
	gpu_texture_t *rt = gpu_create_render_target(w, h, GPU_TEXTURE_FORMAT_RGBA128);
	tab_timeline_copy_sculpt(rt, tmp);
	gpu_delete_texture(tmp);
	return rt;
}

void tab_timeline_import(project_t *raw) {
	tab_timeline_reset();

	if (raw->timeline_frame_rate > 0) {
		tab_timeline_frame_rate = raw->timeline_frame_rate;
	}
	for (i32 i = 0; i < raw->stages->length; ++i) {
		if (raw->stages->buffer[i]->frame_count <= 0) {
			raw->stages->buffer[i]->frame_count = 200;
		}
	}

	if (raw->timeline_layers != NULL) {
		for (i32 i = 0; i < raw->timeline_layers->length; ++i) {
			timeline_layer_keyframe_data_t *d  = raw->timeline_layers->buffer[i];
			tab_timeline_keyframe_t        *kf = NULL;
			if (d->texpaint != NULL) {
				kf                  = calloc(1, sizeof(tab_timeline_keyframe_t));
				kf->frame           = d->frame;
				kf->layer_index     = d->layer_index;
				kf->texpaint        = tab_timeline_tex_from_buffer(d->texpaint, raw->is_bgra);
				kf->texpaint_nor    = d->texpaint_nor != NULL ? tab_timeline_tex_from_buffer(d->texpaint_nor, raw->is_bgra) : NULL;
				kf->texpaint_pack   = d->texpaint_pack != NULL ? tab_timeline_tex_from_buffer(d->texpaint_pack, raw->is_bgra) : NULL;
				kf->texpaint_sculpt = d->texpaint_sculpt != NULL ? tab_timeline_sculpt_from_buffer(d->texpaint_sculpt) : NULL;
				if (kf->texpaint_nor == NULL || kf->texpaint_pack == NULL) {
					tab_timeline_free_keyframe(kf);
					continue;
				}
			}
			else if (d->layer_index >= 0 && d->layer_index < g_project->_->layers->length &&
			         slot_layer_is_layer(g_project->_->layers->buffer[d->layer_index])) {
				// Stored without pixels, the layer holds this state
				slot_layer_t *l = g_project->_->layers->buffer[d->layer_index];
				kf              = tab_timeline_create_keyframe(d->frame, d->layer_index);
				tab_timeline_copy_tex(kf->texpaint, l->texpaint);
				tab_timeline_copy_tex(kf->texpaint_nor, l->texpaint_nor);
				tab_timeline_copy_tex(kf->texpaint_pack, l->texpaint_pack);
				tab_timeline_save_sculpt(&kf->texpaint_sculpt, l);
			}
			else {
				continue;
			}
			// Decoded arrays live inside the project blob, keys own copies
			kf->path_points        = d->path_points != NULL ? f32_array_create_from_array(d->path_points) : NULL;
			kf->path_points_world  = d->path_points_world != NULL ? f32_array_create_from_array(d->path_points_world) : NULL;
			kf->path_points_camera = d->path_points_camera != NULL ? f32_array_create_from_array(d->path_points_camera) : NULL;
			kf->path_points_parent = d->path_points_parent != NULL ? i32_array_create_from_array(d->path_points_parent) : NULL;
			kf->tween              = d->tween;
			any_array_push(tab_timeline_keyframes, kf);
		}
	}

	if (raw->timeline_meshes != NULL) {
		for (i32 i = 0; i < raw->timeline_meshes->length; ++i) {
			timeline_mesh_keyframe_data_t *d  = raw->timeline_meshes->buffer[i];
			tab_timeline_mesh_keyframe_t  *kf = calloc(1, sizeof(tab_timeline_mesh_keyframe_t));
			kf->stage                         = d->stage_index > 0 && d->stage_index <= raw->stages->length ? raw->stages->buffer[d->stage_index - 1] : NULL;
			kf->frame                         = d->frame;
			kf->mesh_index                    = d->mesh_index;
			kf->transform                     = mat4_from_f32_array(d->transform, 0);
			kf->tween                         = d->tween;
			any_array_push(tab_timeline_mesh_keyframes, kf);
		}
	}
	rig_load();
}

// Rig rows follow the camera row: per rig a header row, then its bones
static i32 tab_timeline_bone_row0() {
	return g_project->_->layers->length + g_project->_->paint_objects->length + 1;
}

static i32 tab_timeline_rig_rows() {
	i32 n = 0;
	for (i32 r = 0; r < rig_count(); ++r) {
		n += 1 + rig_at_bone_count(r);
	}
	return n;
}

static i32 tab_timeline_row_count() {
	// Layers, meshes, camera, rigs
	return tab_timeline_bone_row0() + tab_timeline_rig_rows();
}

// Rig and bone of a row, bone is -1 for the rig header row
static bool tab_timeline_row_to_rig(i32 row, i32 *rig, i32 *bone) {
	i32 i = row - tab_timeline_bone_row0();
	for (i32 r = 0; i >= 0 && r < rig_count(); ++r) {
		i32 n = 1 + rig_at_bone_count(r);
		if (i < n) {
			*rig  = r;
			*bone = i - 1;
			return true;
		}
		i -= n;
	}
	return false;
}

static i32 tab_timeline_rig_row(i32 rig, i32 bone) {
	i32 row = tab_timeline_bone_row0();
	for (i32 r = 0; r < rig; ++r) {
		row += 1 + rig_at_bone_count(r);
	}
	return row + 1 + bone;
}

static i32 tab_timeline_row_to_mesh(i32 row) {
	i32 mi = row - g_project->_->layers->length;
	return mi == g_project->_->paint_objects->length ? TAB_TIMELINE_CAMERA : mi;
}

static char *tab_timeline_row_name(i32 row) {
	i32 rig, bone;
	if (tab_timeline_row_to_rig(row, &rig, &bone)) {
		return bone >= 0 ? rig_at_bone_name(rig, bone) : rig_name(rig);
	}
	i32 layer_count = g_project->_->layers->length;
	if (row >= layer_count) {
		return tab_timeline_mesh_name(tab_timeline_row_to_mesh(row));
	}
	slot_layer_t *l = g_project->_->layers->buffer[row];
	return l->name;
}

static char *tab_timeline_script_name(i32 row, i32 frame) {
	char *row_name = string_replace_all_tmp(tab_timeline_row_name(row), " ", "");
	if (tab_timeline_edit_stage != NULL)
		return string_tmp("mesh_%s_%s.frame", row_name, i32_to_string(frame));
	return string_tmp("%s_%s.frame", row_name, i32_to_string(frame));
}

static bool tab_timeline_has_script(i32 row, i32 frame) {
	if (g_project->script_names == NULL || g_project->script_names->length == 0) {
		return false;
	}
	return string_array_index_of(g_project->script_names, tab_timeline_script_name(row, frame)) >= 0;
}

void tab_timeline_edit_script(i32 row, i32 frame) {
	tab_scripts_create(tab_timeline_script_name(row, frame));
	ui_base_show_tab(TAB_SCRIPTS);
}

static void tab_timeline_delete_script(i32 row, i32 frame) {
	if (g_project->script_names == NULL) {
		return;
	}
	i32 i = string_array_index_of(g_project->script_names, tab_timeline_script_name(row, frame));
	if (i >= 0) {
		array_splice((any_array_t *)g_project->script_datas, i, 1);
		array_splice((any_array_t *)g_project->script_names, i, 1);
	}
}

static bool tab_timeline_is_frame_script(char *name, char *prefix) {
	if (!starts_with(name, prefix) || !ends_with(name, ".frame")) {
		return false;
	}
	i32 start = string_length(prefix);
	i32 end   = string_length(name) - string_length(".frame");
	if (end <= start) {
		return false;
	}
	for (i32 i = start; i < end; ++i) { // Only "<name>_<frame>.frame" belongs to this row
		if (name[i] < '0' || name[i] > '9') {
			return false;
		}
	}
	return true;
}

static void tab_timeline_delete_row_scripts(char *row_name) {
	if (g_project->script_names == NULL) {
		return;
	}
	char *prefix = string("%s_", string_replace_all(row_name, " ", ""));

	i32 row_count = tab_timeline_row_count();
	for (i32 ri = 0; ri < row_count; ++ri) {
		if (string_equals(string("%s_", string_replace_all(tab_timeline_row_name(ri), " ", "")), prefix)) {
			return;
		}
	}

	for (i32 i = g_project->script_names->length - 1; i >= 0; --i) {
		if (tab_timeline_is_frame_script(g_project->script_names->buffer[i], prefix)) {
			array_splice((any_array_t *)g_project->script_datas, i, 1);
			array_splice((any_array_t *)g_project->script_names, i, 1);
		}
	}
}

static void tab_timeline_sync_layer_rows(any_array_t *ar) {
	if (ar == NULL) {
		return;
	}
	for (i32 i = ar->length - 1; i >= 0; --i) {
		tab_timeline_keyframe_t *kf = ar->buffer[i];
		if (kf->layer == NULL && kf->layer_index >= 0 && kf->layer_index < g_project->_->layers->length) {
			kf->layer = g_project->_->layers->buffer[kf->layer_index];
		}
		i32 index = kf->layer != NULL ? array_index_of(g_project->_->layers, kf->layer) : -1;
		if (index < 0) {
			array_splice(ar, i, 1);
			tab_timeline_free_keyframe(kf);
			continue;
		}
		kf->layer_index = index;
	}
}

static void tab_timeline_sync_mesh_rows(any_array_t *ar) {
	if (ar == NULL) {
		return;
	}
	for (i32 i = ar->length - 1; i >= 0; --i) {
		tab_timeline_mesh_keyframe_t *kf = ar->buffer[i];
		if (kf->mesh_index == TAB_TIMELINE_CAMERA) {
			continue;
		}
		if (kf->mesh == NULL && kf->mesh_index >= 0 && kf->mesh_index < g_project->_->paint_objects->length) {
			kf->mesh = g_project->_->paint_objects->buffer[kf->mesh_index];
		}
		i32 index = kf->mesh != NULL ? array_index_of(g_project->_->paint_objects, kf->mesh) : -1;
		if (index < 0) {
			array_splice(ar, i, 1);
			free(kf);
			continue;
		}
		kf->mesh_index = index;
	}
}

void tab_timeline_sync() {
	if (g_project->_->layers == NULL || g_project->_->paint_objects == NULL) {
		return;
	}
	tab_timeline_sync_layer_rows(tab_timeline_keyframes);
	tab_timeline_sync_mesh_rows(tab_timeline_mesh_keyframes);

	i32 row_count = tab_timeline_row_count();
	if (g_config->tools == TOOLS_OBJECT && tab_timeline_selected_row < g_project->_->layers->length) {
		tab_timeline_selected_row = g_project->_->layers->length;
	}
	if (tab_timeline_selected_row >= row_count) {
		tab_timeline_selected_row = row_count > 0 ? row_count - 1 : 0;
	}
}

void tab_timeline_on_mesh_deleted(char *mesh_name) {
	if (mesh_name != NULL) {
		tab_timeline_delete_row_scripts(mesh_name);
	}
	tab_timeline_sync();
}

static bool tab_timeline_can_delete() {
	i32 rig, bone;
	if (tab_timeline_row_to_rig(tab_timeline_selected_row, &rig, &bone)) {
		return rig_at_key_exists(rig, bone, tab_timeline_selected_frame) || tab_timeline_has_script(tab_timeline_selected_row, tab_timeline_selected_frame);
	}
	i32  layer_count = g_project->_->layers->length;
	bool is_mesh     = tab_timeline_selected_row >= layer_count;
	bool has_kf;
	if (!is_mesh) {
		has_kf = tab_timeline_keyframes != NULL && tab_timeline_find_keyframe(tab_timeline_selected_frame, tab_timeline_selected_row) >= 0;
	}
	else {
		i32 mi = tab_timeline_row_to_mesh(tab_timeline_selected_row);
		has_kf = tab_timeline_mesh_keyframes != NULL && tab_timeline_find_mesh_keyframe(tab_timeline_selected_frame, mi) >= 0;
	}
	return has_kf || tab_timeline_has_script(tab_timeline_selected_row, tab_timeline_selected_frame);
}

static void tab_timeline_delete_selected() {
	i32 rig, bone;
	if (tab_timeline_row_to_rig(tab_timeline_selected_row, &rig, &bone)) {
		rig_set_active(rig);
		if (bone >= 0) {
			rig_key_remove(bone, tab_timeline_selected_frame);
		}
		else {
			rig_key_remove_all(tab_timeline_selected_frame);
		}
		tab_timeline_delete_script(tab_timeline_selected_row, tab_timeline_selected_frame);
		return;
	}
	i32  layer_count = g_project->_->layers->length;
	bool is_mesh     = tab_timeline_selected_row >= layer_count;

	if (!is_mesh) {
		tab_timeline_pending_rm_frame = tab_timeline_selected_frame;
		tab_timeline_pending_rm_layer = tab_timeline_selected_row;
		sys_notify_on_next_frame(&tab_timeline_remove_keyframe_on_next_frame, NULL);
	}
	else {
		tab_timeline_pending_mesh_rm_frame = tab_timeline_selected_frame;
		tab_timeline_pending_mesh_rm_index = tab_timeline_row_to_mesh(tab_timeline_selected_row);
		sys_notify_on_next_frame(&tab_timeline_remove_mesh_keyframe_on_next_frame, NULL);
	}

	tab_timeline_delete_script(tab_timeline_selected_row, tab_timeline_selected_frame);
}

static void tab_timeline_run_frame_scripts(i32 frame) {
	if (g_project->script_names == NULL || g_project->script_names->length == 0) {
		return;
	}
	i32 row_count = tab_timeline_row_count();
	for (i32 ri = 0; ri < row_count; ri++) {
		if (tab_timeline_edit_stage != NULL && (ri < g_project->_->layers->length || !tab_timeline_mesh_in_edit(tab_timeline_row_to_mesh(ri))))
			continue;
		i32 i = string_array_index_of(g_project->script_names, tab_timeline_script_name(ri, frame));
		if (i >= 0) {
			minic_ctx_free(minic_eval(string("void main() {\n%s\n}", g_project->script_datas->buffer[i])));
		}
	}
}

typedef struct {
	char  *name;
	i32    frame;
	i32    mesh_index;
	mat4_t transform;
	bool   has_transform;
} tab_timeline_script_key_t;

static void tab_timeline_add_named_keyframe_on_next_frame(void *data) {
	tab_timeline_script_key_t *key = data;
	if (key->has_transform && string_equals(tab_timeline_mesh_name(key->mesh_index), key->name)) {
		tab_timeline_add_mesh_keyframe_at(key->frame, key->mesh_index, key->transform, true);
		tab_timeline_redraw_status();
		return;
	}
	for (i32 row = 0; row < tab_timeline_row_count(); ++row) {
		if (!string_equals(tab_timeline_row_name(row), key->name)) {
			continue;
		}
		if (row < g_project->_->layers->length) {
			tab_timeline_add_keyframe(key->frame, row, true);
		}
		else {
			i32 mi = tab_timeline_row_to_mesh(row);
			tab_timeline_add_mesh_keyframe_at(key->frame, mi, tab_timeline_capture_mesh(mi), true);
		}
		tab_timeline_redraw_status();
		return;
	}
}

void tab_timeline_add_named_keyframe(char *name, i32 frame) {
	tab_timeline_init();
	if (name == NULL || frame < 0 || frame >= tab_timeline_get_max_frames()) {
		return;
	}
	tab_timeline_script_key_t *key = calloc(1, sizeof(tab_timeline_script_key_t));
	key->name                      = string_copy(name);
	key->frame                     = frame;
	i32 layer_count                = g_project->_->layers->length;
	i32 row                        = 0;
	while (row < layer_count && !string_equals(tab_timeline_row_name(row), name)) {
		++row;
	}
	if (row == layer_count) {
		for (; row < tab_timeline_row_count(); ++row) {
			if (!string_equals(tab_timeline_row_name(row), name)) {
				continue;
			}
			i32 mi = tab_timeline_row_to_mesh(row);
			if (tab_timeline_mesh_in_edit(mi)) {
				key->mesh_index    = mi;
				key->transform     = tab_timeline_capture_mesh(mi);
				key->has_transform = true;
			}
			break;
		}
	}
	sys_notify_on_next_frame(&tab_timeline_add_named_keyframe_on_next_frame, key);
}

void tab_timeline_play() {
	tab_timeline_init();
	tab_timeline_playing    = true;
	tab_timeline_play_time  = sys_time();
	tab_timeline_last_frame = -1; // Ensure frame 0 scripts run
}

void tab_timeline_resume() {
	if (!tab_timeline_playing) {
		sys_notify_on_next_frame(&tab_timeline_play_on_next_frame, NULL);
	}
}

void tab_timeline_pause() {
	tab_timeline_playing = false;
	tab_timeline_set_frame(tab_timeline_selected_frame);
}

void tab_timeline_eval_frame(i32 frame, bool run_scripts) {
	frame                       = (i32)math_min(math_max(frame, 0), tab_timeline_get_max_frames() - 1);
	tab_timeline_selected_frame = frame;
	tab_timeline_last_frame     = frame;
	tab_timeline_pending_from   = -1;
	tab_timeline_pending_to     = -1;
	if (tab_timeline_mesh_keyframes != NULL) {
		tab_timeline_load_mesh_keyframes((f32)frame, false, (f64)frame);
	}
	if (run_scripts) {
		tab_timeline_run_frame_scripts(frame);
	}
	tab_timeline_reskin((f64)frame);
	sim_world_update();
	nodes_mesh_frame_changed();
	nodes_mesh_refresh();
}

void tab_timeline_set_frame(i32 frame) {
	frame                       = (i32)math_min(math_max(frame, 0), tab_timeline_get_max_frames() - 1);
	tab_timeline_selected_frame = frame;
	tab_timeline_play_time      = sys_time() - (f64)frame / tab_timeline_frame_rate;
	if (tab_timeline_playing || frame == tab_timeline_last_frame) {
		return;
	}
	if (tab_timeline_pending_to < 0) {
		tab_timeline_pending_from = tab_timeline_last_frame;
		sys_notify_on_next_frame(&tab_timeline_frame_change_on_next_frame, NULL);
	}
	tab_timeline_pending_to = frame;
	tab_timeline_last_frame = frame;
}

static i32 tab_timeline_next_capture_stage(i32 from) {
	for (i32 i = from; i < g_project->stages->length; ++i) {
		if (g_project->stages->buffer[i]->nested_mesh == NULL) {
			return i;
		}
	}
	return -1;
}

static void tab_timeline_capture_end() {
	bool     was_all                = tab_timeline_capture_all;
	stage_t *prev_stage             = tab_timeline_capture_prev_stage;
	tab_timeline_capturing          = false;
	tab_timeline_capture_all        = false;
	tab_timeline_capture_prev_stage = NULL;
	tab_timeline_playing            = false;
	if (viewport_recording) {
		viewport_capture_video_end();
	}
	i32 t = (i32)(iron_time() - viewport_video_start);
	console_info(string_tmp("%s %02d:%02d", tr("Video captured in"), t / 60, t % 60));
	if (was_all && prev_stage != NULL) {
		i32 idx = array_index_of(g_project->stages, prev_stage);
		if (idx >= 0 && idx != tab_stages_selected) {
			tab_stages_selected = idx;
			tab_stages_apply(prev_stage);
		}
		else {
			tab_stages_apply_visibility(tab_stages_get_stage(), false);
		}
	}
	else {
		tab_stages_apply_visibility(tab_stages_get_stage(), false);
	}
	ui_dock_redraw(TAB_AREA_SIDEBAR0);
	if (tab_timeline_capture_camera) {
		// Camera keys off again and back to the editor view
		tab_timeline_capture_camera           = false;
		*tab_timeline_camera_enabled_handle() = false;
		tab_timeline_set_mesh_transform(TAB_TIMELINE_CAMERA, tab_timeline_capture_view);
		g_context->ddirty = 2;
	}
	if (tab_timeline_capture_compass) {
		tab_timeline_capture_compass = false;
		g_context->show_compass      = true;
		g_context->ddirty            = 2;
	}
}

static void tab_timeline_capture_on_next_frame(void *data) {
	if (tab_timeline_playing || viewport_recording) {
		return;
	}
	bool all   = (intptr_t)data != 0;
	i32  first = all ? tab_timeline_next_capture_stage(0) : -1;
	if (all && first < 0) {
		return;
	}
	viewport_capture_video_begin();
	if (!viewport_recording) {
		return;
	}
	// Keep current viewport eye visibility in the active stage before switching to render visibility
	stage_t *cur_stage = tab_stages_get_stage();
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		object_t *o = g_project->_->paint_objects->buffer[i]->base;
		if (string_array_index_of(cur_stage->objects, o->name) >= 0) {
			tab_stages_set_hidden(cur_stage, o->name, !o->visible);
		}
	}
	tab_timeline_capturing           = true;
	tab_timeline_capture_all         = all;
	tab_timeline_capture_prev_stage  = all ? cur_stage : NULL;
	tab_timeline_capture_stage_index = all ? first : tab_stages_selected;
	tab_timeline_capture_view        = scene_camera->base->transform->local;
	if (all && first != tab_stages_selected) {
		tab_stages_selected = first;
		tab_stages_apply(g_project->stages->buffer[first]);
	}
	else {
		tab_stages_apply_visibility(cur_stage, true);
	}
	ui_dock_redraw(TAB_AREA_SIDEBAR0);
	tab_timeline_set_frame(0);
	tab_timeline_play_on_next_frame(NULL);
	// Record what the player shows: a keyed camera follows its keys
	if (!tab_timeline_camera_enabled() && (all || tab_timeline_mesh_keyed(TAB_TIMELINE_CAMERA))) {
		tab_timeline_capture_camera           = true;
		*tab_timeline_camera_enabled_handle() = true;
	}
	if (g_context->show_compass) {
		tab_timeline_capture_compass = true;
		g_context->show_compass      = false;
	}
	tab_timeline_last_frame    = -1;
	tab_timeline_capture_frame = 0;
	tab_timeline_capture_total = 0;
	viewport_video_stepped     = true;
	viewport_video_time        = -1.0;
}

void tab_timeline_update() {
	tab_timeline_init();
	tab_timeline_sync();
	if (tab_timeline_capturing && (!tab_timeline_playing || !viewport_recording)) {
		tab_timeline_capture_end();
	}
	static bool was_playing = false;
	if (!tab_timeline_playing) {
		if (was_playing) {
			was_playing = false;
			ui_dock_redraw(TAB_AREA_SIDEBAR0);
		}
		project_reskin_pending();
		if (tab_timeline_mesh_refresh_pending) {
			tab_timeline_mesh_refresh_pending = false;
			ops_mesh_transform_changed();
		}
		sim_world_update();
		nodes_mesh_frame_changed();
		nodes_mesh_refresh(); // Meshes made from skinned meshes
		return;
	}
	was_playing = true;
	iron_delay_idle_sleep();

	// Keep nested clips continuous when the main timeline wraps
	f64 playback_frame = (sys_time() - tab_timeline_play_time) * tab_timeline_frame_rate;
	if (tab_timeline_play_time == tab_timeline_play_time_last && playback_frame >= floor(tab_timeline_play_frame_last) + 2.0) {
		// Fell behind - enter the next frame instead of skipping to the clock
		playback_frame         = floor(tab_timeline_play_frame_last) + 1.0;
		tab_timeline_play_time = sys_time() - playback_frame / tab_timeline_frame_rate;
	}
	tab_timeline_play_time_last  = tab_timeline_play_time;
	tab_timeline_play_frame_last = playback_frame;
	i32 max_frames               = tab_timeline_get_max_frames();
	if (tab_timeline_capturing) {
		// Step one frame per recorded video frame, however long it takes to render
		if (viewport_video_time >= 0.0) {
			// Previous frame was not recorded yet, keep the path tracer accumulating
			return;
		}
		g_context->ddirty = 2;
		playback_frame    = tab_timeline_capture_frame;
		if (playback_frame >= max_frames) {
			i32 next_stage = tab_timeline_capture_all ? tab_timeline_next_capture_stage(tab_timeline_capture_stage_index + 1) : -1;
			if (next_stage >= 0) {
				tab_timeline_capture_stage_index = next_stage;
				tab_stages_selected              = next_stage;
				tab_stages_apply(g_project->stages->buffer[next_stage]);
				ui_dock_redraw(TAB_AREA_SIDEBAR0);
				if (tab_timeline_capture_camera && !tab_timeline_mesh_keyed(TAB_TIMELINE_CAMERA)) {
					tab_timeline_set_mesh_transform(TAB_TIMELINE_CAMERA, tab_timeline_capture_view);
				}
				tab_timeline_capture_frame = 0;
				tab_timeline_last_frame    = -1;
				max_frames                 = tab_timeline_get_max_frames();
				playback_frame             = 0;
			}
			else {
				// Played once, the last frame was already recorded
				tab_timeline_capture_end();
				return;
			}
		}
		tab_timeline_capture_frame++;
		viewport_video_time = (f64)tab_timeline_capture_total / tab_timeline_frame_rate;
		tab_timeline_capture_total++;
	}
	float frame_f = (float)fmod(playback_frame, max_frames);
	i32   frame_i = (i32)frame_f;

	tab_timeline_selected_frame = frame_i;

	if (frame_i != tab_timeline_last_frame) {
		tab_timeline_last_frame = frame_i;
		if (!base_player) {
			ui_dock_redraw(TAB_AREA_STATUS);
		}
		tab_timeline_load_from_keyframes(frame_i);
		tab_timeline_run_frame_scripts(frame_i);
	}

	tab_timeline_reskin(playback_frame);

	if (tab_timeline_keyframes != NULL) {
		tab_timeline_tween_from_keyframes(frame_f);
	}
	sim_world_update();
	if (tab_timeline_mesh_keyframes != NULL) {
		tab_timeline_load_mesh_keyframes(frame_f, false, playback_frame);
	}
	nodes_mesh_frame_changed();
	nodes_mesh_refresh();
}

// Rig bones

static char *tab_timeline_bone_name     = "";
static bool  tab_timeline_bone_box_init = false;
static f32   tab_timeline_bone_pose[6];
static f32   tab_timeline_bone_rest[6];

static void tab_timeline_bone_box_draw() {
	i32 b = rig_selected();
	if (b < 0) {
		ui_box_hide();
		return;
	}
	if (tab_timeline_bone_box_init) {
		tab_timeline_bone_name     = string_copy(rig_bone_name(b));
		tab_timeline_bone_box_init = false;
	}
	ui_text_input(&tab_timeline_bone_name, tr("Name"), UI_ALIGN_LEFT, true, false);
	if (ui_item_changed()) {
		rig_bone_rename(b, tab_timeline_bone_name);
	}

	for (i32 c = 0; c < 6; ++c) {
		tab_timeline_bone_pose[c] = rig_bone_get(b, c);
		tab_timeline_bone_rest[c] = rig_bone_get(b, 6 + c);
	}
	char *axes[] = {"X", "Y", "Z"};
	bool  posed  = false;
	bool  rested = false;
	ui_text(string_tmp("%s - %s %d", tr("Pose"), tr("Frame"), tab_timeline_selected_frame), UI_ALIGN_LEFT, 0x00000000);
	ui_row3();
	for (i32 c = 0; c < 3; ++c) {
		ui_slider(&tab_timeline_bone_pose[c], string_tmp("%s %s", tr("Rot"), axes[c]), -180.0, 180.0, true, 1.0, true, UI_ALIGN_RIGHT, true);
		posed = posed || ui_item_changed();
	}
	ui_row3();
	for (i32 c = 3; c < 6; ++c) {
		ui_slider(&tab_timeline_bone_pose[c], string_tmp("%s %s", tr("Loc"), axes[c - 3]), -1.0, 1.0, true, 1000.0, true, UI_ALIGN_RIGHT, true);
		posed = posed || ui_item_changed();
	}
	f32 *p = tab_timeline_bone_pose;
	if (posed) {
		rig_pose(b, p[0], p[1], p[2], p[3], p[4], p[5]);
	}

	ui_row3();
	if (ui_button(tr("Key"), UI_ALIGN_CENTER, "")) {
		rig_key(b, tab_timeline_selected_frame);
	}
	g_ui->enabled = rig_key_exists(b, tab_timeline_selected_frame);
	if (ui_button(tr("Delete Key"), UI_ALIGN_CENTER, "")) {
		rig_key_remove(b, tab_timeline_selected_frame);
	}
	g_ui->enabled = true;
	if (ui_button(tr("Reset Pose"), UI_ALIGN_CENTER, "")) {
		rig_pose(b, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0);
	}

	ui_text(string_tmp("%s - %s %s", tr("Rest"), tr("Parent"), rig_bone_parent(b) >= 0 ? rig_bone_name(rig_bone_parent(b)) : "-"), UI_ALIGN_LEFT, 0x00000000);
	for (i32 r = 0; r < 2; ++r) {
		ui_row3();
		for (i32 c = 0; c < 3; ++c) {
			ui_slider(&tab_timeline_bone_rest[r * 3 + c], string_tmp("%s %s", r == 0 ? tr("Head") : tr("Tail"), axes[c]), -2.0, 2.0, true, 1000.0, true,
			          UI_ALIGN_RIGHT, true);
			rested = rested || ui_item_changed();
		}
	}
	f32 *h = tab_timeline_bone_rest;
	if (rested) {
		rig_bone_set_rest(b, h[0], h[1], h[2], h[3], h[4], h[5]);
	}

	ui_row2();
	if (ui_button(tr("Remove Bone"), UI_ALIGN_CENTER, "")) {
		rig_bone_remove(b);
		ui_box_hide();
		return;
	}
	if (ui_button(tr("OK"), UI_ALIGN_CENTER, "") || g_ui->is_return_down) {
		ui_box_hide();
	}
}

static void tab_timeline_bone_box_show() {
	if (rig_selected() < 0) {
		return;
	}
	tab_timeline_bone_box_init = true;
	ui_box_show_custom(&tab_timeline_bone_box_draw, 500, 330, NULL, true, tr("Bone"));
}

// Selects a rig row, bone -1 selects the rig itself
static void tab_timeline_rig_select(i32 rig, i32 bone) {
	rig_set_active(rig);
	rig_select(bone);
	if (rig_get_active() >= 0) {
		tab_timeline_selected_row = tab_timeline_rig_row(rig_get_active(), bone);
	}
}

static void tab_timeline_bone_select(i32 bone) {
	tab_timeline_rig_select(rig_get_active(), bone);
}

static char *tab_timeline_rig_name     = "";
static bool  tab_timeline_rig_box_init = false;

static void tab_timeline_duplicate_rig_on_next_frame(void *_) {
	tab_timeline_rig_select(rig_duplicate(rig_get_active()), -1);
	ops_mesh_merge(NULL);
}

static void tab_timeline_rig_box_draw() {
	i32 r = rig_get_active();
	if (r < 0) {
		ui_box_hide();
		return;
	}
	if (tab_timeline_rig_box_init) {
		tab_timeline_rig_name     = string_copy(rig_name(r));
		tab_timeline_rig_box_init = false;
	}
	ui_text_input(&tab_timeline_rig_name, tr("Name"), UI_ALIGN_LEFT, true, false);
	if (ui_item_changed()) {
		rig_rename(r, tab_timeline_rig_name);
	}
	ui_row3();
	if (ui_button(tr("Duplicate"), UI_ALIGN_CENTER, "")) {
		ui_box_hide();
		sys_notify_on_next_frame(&tab_timeline_duplicate_rig_on_next_frame, NULL);
		return;
	}
	if (ui_button(tr("Remove Rig"), UI_ALIGN_CENTER, "")) {
		rig_remove(r);
		ui_box_hide();
		return;
	}
	if (ui_button(tr("OK"), UI_ALIGN_CENTER, "") || g_ui->is_return_down) {
		ui_box_hide();
	}
}

static void tab_timeline_rig_box_show() {
	tab_timeline_rig_box_init = true;
	ui_box_show_custom(&tab_timeline_rig_box_draw, 400, 140, NULL, true, tr("Rig"));
}

static void tab_timeline_new_rig_on_next_frame(void *_) {
	i32 r = rig_create("");
	tab_timeline_rig_select(r, -1);
	tab_timeline_rig_box_show();
}

// New bone continuing the selected one, or a root bone in the middle of the selected mesh
static void tab_timeline_add_bone_on_next_frame(void *_) {
	i32 parent = rig_selected();
	f32 h[3]   = {0.0, 0.0, 0.0};
	f32 t[3];
	if (parent >= 0) {
		for (i32 k = 0; k < 3; ++k) {
			h[k] = rig_bone_get(parent, 9 + k);
			t[k] = h[k] + (h[k] - rig_bone_get(parent, 6 + k)) * 0.5;
		}
	}
	else {
		mesh_object_t  *o     = g_context->paint_object;
		vertex_array_t *pa    = mesh_data_get_vertex_array(o->data, "pos");
		f32             lo[3] = {1e30, 1e30, 1e30};
		f32             hi[3] = {-1e30, -1e30, -1e30};
		for (i32 i = 0; i < (i32)pa->values->length / 4; ++i) {
			for (i32 k = 0; k < 3; ++k) {
				f32 v = pa->values->buffer[i * 4 + k] / 32767.0 * o->data->scale_pos;
				lo[k] = math_min(lo[k], v);
				hi[k] = math_max(hi[k], v);
			}
		}
		if (lo[0] > hi[0]) { // No vertices, such as the rig object
			for (i32 k = 0; k < 3; ++k) {
				lo[k] = hi[k] = 0.0;
			}
		}
		mat4_t m = o->base->transform->world;
		vec4_t c = vec4_apply_mat4((vec4_t){(lo[0] + hi[0]) / 2.0, (lo[1] + hi[1]) / 2.0, (lo[2] + hi[2]) / 2.0, 1.0}, m);
		vec4_t e = vec4_apply_mat4((vec4_t){(lo[0] + hi[0]) / 2.0, (lo[1] + hi[1]) / 2.0, hi[2], 1.0}, m);
		h[0]     = c.x;
		h[1]     = c.y;
		h[2]     = c.z;
		t[0]     = c.x;
		t[1]     = c.y;
		t[2]     = c.z + math_max(math_abs(e.z - c.z), 0.1);
		if (rig_get_active() < 0) {
			rig_create("");
		}
		rig_to_local(h);
		rig_to_local(t);
	}
	tab_timeline_bone_select(rig_bone_add("", parent, h[0], h[1], h[2], t[0], t[1], t[2]));
	tab_timeline_bone_box_show();
}

static bool tab_timeline_bind_selected_target(mesh_object_t *o) {
	return o == g_context->paint_object || tab_meshes_is_selected(o);
}

static void tab_timeline_bind_on_next_frame(void *data) {
	i32 mode = (i32)(intptr_t)data; // 0 automatic weights, 1 rigid to the selected bone, 2 unbind
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *o = g_project->_->paint_objects->buffer[i];
		if (!tab_timeline_bind_selected_target(o)) {
			continue;
		}
		if (mode == 0) {
			rig_bind(o->base, 0.0);
		}
		else if (mode == 1) {
			rig_bind_bone(o->base, rig_selected());
		}
		else {
			rig_unbind(o->base);
		}
	}
}

void tab_timeline_draw_frame_context_menu() {
	i32 rig, bone;
	if (tab_timeline_row_to_rig(tab_timeline_selected_row, &rig, &bone)) {
		if (bone >= 0 && ui_menu_button(tr("Pose"), "", ICON_EDIT)) {
			tab_timeline_bone_box_show();
		}
		if (bone < 0 && ui_menu_button(tr("Rig"), "", ICON_EDIT)) {
			tab_timeline_rig_box_show();
		}
		if (ui_menu_button(tr("Edit Script"), "", ICON_EDIT)) {
			tab_timeline_edit_script(tab_timeline_selected_row, tab_timeline_selected_frame);
		}
		g_ui->enabled = tab_timeline_can_delete();
		if (ui_menu_button(tr("Delete"), "delete", ICON_DELETE)) {
			tab_timeline_delete_selected();
		}
		g_ui->enabled = true;
		return;
	}

	i32  layer_count = g_project->_->layers->length;
	bool is_mesh     = tab_timeline_selected_row >= layer_count;
	bool has_kf;
	i32  mesh_kfi  = -1;
	i32  layer_kfi = -1;
	if (!is_mesh) {
		layer_kfi = tab_timeline_keyframes != NULL ? tab_timeline_find_keyframe(tab_timeline_selected_frame, tab_timeline_selected_row) : -1;
		has_kf    = layer_kfi >= 0;
	}
	else {
		i32 mi   = tab_timeline_row_to_mesh(tab_timeline_selected_row);
		mesh_kfi = tab_timeline_mesh_keyframes != NULL ? tab_timeline_find_mesh_keyframe(tab_timeline_selected_frame, mi) : -1;
		has_kf   = mesh_kfi >= 0;
	}

	if (ui_menu_button(tr("Edit Script"), "", ICON_EDIT)) {
		tab_timeline_edit_script(tab_timeline_selected_row, tab_timeline_selected_frame);
	}

	g_ui->enabled = has_kf;
	bool tween    = false;
	if (g_ui->enabled) {
		tween = is_mesh ? ((tab_timeline_mesh_keyframe_t *)tab_timeline_mesh_keyframes->buffer[mesh_kfi])->tween
		                : ((tab_timeline_keyframe_t *)tab_timeline_keyframes->buffer[layer_kfi])->tween;
	}
	ui_check(&tween, tr("Tween"), "");
	if (g_ui->enabled && ui_item_changed()) {
		if (is_mesh) {
			((tab_timeline_mesh_keyframe_t *)tab_timeline_mesh_keyframes->buffer[mesh_kfi])->tween = tween;
		}
		else {
			((tab_timeline_keyframe_t *)tab_timeline_keyframes->buffer[layer_kfi])->tween = tween;
		}
		ui_menu_keep_open = true;
	}

	bool has_script = tab_timeline_has_script(tab_timeline_selected_row, tab_timeline_selected_frame);
	g_ui->enabled   = has_kf || has_script;
	if (ui_menu_button(tr("Delete"), "delete", ICON_DELETE)) {
		tab_timeline_delete_selected();
	}
	g_ui->enabled = true;
}

void tab_timeline_draw_edit() {
	ui_menu_align();
	ui_slider_int(&tab_timeline_frame_rate, tr("Frame Rate"), 1, 60, false, true, UI_ALIGN_RIGHT, true);
	if (ui_item_changed()) {
		ui_menu_keep_open = true;
	}

	i32 *frame_count = &tab_stages_get_stage()->frame_count;
	ui_menu_align();
	ui_slider_int(frame_count, tr("Frame Count"), 1, 200, false, true, UI_ALIGN_RIGHT, true);
	if (ui_item_changed()) {
		if (*frame_count < 1) {
			*frame_count = 1;
		}
		if (tab_timeline_selected_frame >= *frame_count) {
			tab_timeline_set_frame(*frame_count - 1);
		}
		ui_menu_keep_open = true;
		tab_timeline_redraw_status();
	}

	if (!viewport_recording && ui_menu_button(tr("Capture Stage"), "", ICON_MOVIE)) {
		sys_notify_on_next_frame(&tab_timeline_capture_on_next_frame, (void *)(intptr_t)0);
	}
	if (!viewport_recording && ui_menu_button(tr("Capture Movie"), "", ICON_MOVIE)) {
		sys_notify_on_next_frame(&tab_timeline_capture_on_next_frame, (void *)(intptr_t)1);
	}
	if (viewport_recording && ui_menu_button(tr("Stop Capture"), "", ICON_STOP)) {
		viewport_capture_video_end();
	}

	if (ui_menu_button(tr("Clear"), "", ICON_ERASE)) {
		sys_notify_on_next_frame(&tab_timeline_clear_on_next_frame, NULL);
	}

	ui_menu_separator();

	if (ui_menu_button(tr("New Rig"), "", ICON_PLUS)) {
		sys_notify_on_next_frame(&tab_timeline_new_rig_on_next_frame, NULL);
	}
	g_ui->enabled = g_context->paint_object != NULL;
	if (ui_menu_button(tr("Add Bone"), "", ICON_PLUS)) {
		sys_notify_on_next_frame(&tab_timeline_add_bone_on_next_frame, NULL);
	}
	g_ui->enabled = rig_bone_count() > 0;
	if (ui_menu_button(tr("Bind Selected"), "", ICON_LINK)) {
		sys_notify_on_next_frame(&tab_timeline_bind_on_next_frame, (void *)(intptr_t)0);
	}
	g_ui->enabled = rig_selected() >= 0;
	if (ui_menu_button(tr("Bind Selected to Bone"), "", ICON_LINK)) {
		sys_notify_on_next_frame(&tab_timeline_bind_on_next_frame, (void *)(intptr_t)1);
	}
	g_ui->enabled = true;
	if (ui_menu_button(tr("Unbind Selected"), "", ICON_DELETE)) {
		sys_notify_on_next_frame(&tab_timeline_bind_on_next_frame, (void *)(intptr_t)2);
	}
}

static char *tab_timeline_stage_name   = "";
static char *tab_timeline_stage_search = "";

static int tab_timeline_sort_objects(const void *pa, const void *pb) {
	mesh_object_t *a = *(mesh_object_t **)pa;
	mesh_object_t *b = *(mesh_object_t **)pb;
	return strcmp(a->base->name, b->base->name);
}

static int tab_timeline_sort_layers(const void *pa, const void *pb) {
	slot_layer_t *a = *(slot_layer_t **)pa;
	slot_layer_t *b = *(slot_layer_t **)pb;
	return strcmp(a->name, b->name);
}

void tab_timeline_stage_edit_box_draw() {
	stage_t *s = tab_stages_get_stage();

	if (tab_timeline_stage_edit_init) {
		tab_timeline_stage_name   = string_copy(s->name);
		tab_timeline_stage_search = "";
		ui_start_text_edit(&tab_timeline_stage_name, UI_ALIGN_LEFT);
		tab_timeline_stage_edit_init = false;
	}

	char *name = ui_text_input(&tab_timeline_stage_name, tr("Name"), UI_ALIGN_LEFT, true, false);

	if (s->nested_mesh != NULL) {
		if (ui_icon_button(tr("OK"), ICON_CHECK, UI_ALIGN_CENTER)) {
			if (string_length(name) > 0)
				s->name = string_copy(name);
			ui_box_hide();
		}
		return;
	}

	ui_text_input(&tab_timeline_stage_search, tr("Search"), UI_ALIGN_LEFT, true, true);
	char *search = to_lower_case(tab_timeline_stage_search);

	ui_text(tr("Meshes"), UI_ALIGN_LEFT, 0x00000000);

	any_array_t *objects = array_slice((any_array_t *)g_project->_->paint_objects, 0, g_project->_->paint_objects->length);
	array_sort(objects, &tab_timeline_sort_objects);
	for (i32 i = 0; i < objects->length; ++i) {
		mesh_object_t *o = objects->buffer[i];
		if (string_index_of(to_lower_case(o->base->name), search) < 0) {
			continue;
		}
		i32  idx      = string_array_index_of(s->objects, o->base->name);
		bool in_stage = idx >= 0;
		ui_check(&in_stage, o->base->name, "");
		if (ui_item_changed()) {
			if (in_stage) {
				string_array_push(s->objects, o->base->name);
			}
			else {
				array_splice(s->objects, idx, 1);
			}

			o->base->visible = in_stage;
			tab_stages_set_hidden(s, o->base->name, false);
			tab_stages_set_render_hidden(s, o->base->name, false);
			ops_mesh_visibility_changed();
			ops_physics_apply_stage(s);
			ui_dock_redraw(TAB_AREA_SIDEBAR0);
		}
	}
	array_delete(objects);

	if (g_config->tools != TOOLS_OBJECT) {
		ui_text(tr("Layers"), UI_ALIGN_LEFT, 0x00000000);

		any_array_t *layers = array_slice((any_array_t *)g_project->_->layers, 0, g_project->_->layers->length);
		array_sort(layers, &tab_timeline_sort_layers);
		for (i32 i = 0; i < layers->length; ++i) {
			slot_layer_t *l = layers->buffer[i];
			if (string_index_of(to_lower_case(l->name), search) < 0) {
				continue;
			}
			i32  idx      = string_array_index_of(s->layers, l->name);
			bool in_stage = idx >= 0;
			ui_check(&in_stage, l->name, "");
			if (ui_item_changed()) {
				if (in_stage) {
					string_array_push(s->layers, l->name);
				}
				else {
					array_splice(s->layers, idx, 1);
				}
				ui_dock_redraw(TAB_AREA_SIDEBAR0);
			}
		}
		array_delete(layers);
	}
	ui_end_element();

	if (ui_icon_button(tr("OK"), ICON_CHECK, UI_ALIGN_CENTER) || g_ui->is_return_down) {
		if (string_length(name) > 0) {
			s->name = string_copy(name);
		}
		ui_box_hide();
	}
}

void tab_timeline_draw_stage_menu() {
	if (ui_menu_button(tr("New"), "", ICON_PLUS)) {
		stage_t *s = tab_stages_create_stage(string("%s %s", tr("Stage"), i32_to_string(g_project->stages->length + 1)));
		any_array_push(g_project->stages, s);
		tab_stages_selected = g_project->stages->length - 1;
		sys_notify_on_next_frame(&tab_timeline_apply_stage_on_next_frame, s);
	}

	g_ui->enabled = g_project->stages->length > 1;
	if (ui_menu_button(tr("Remove"), "", ICON_DELETE)) {
		array_splice(g_project->stages, tab_stages_selected, 1);
		if (tab_stages_selected >= g_project->stages->length) {
			tab_stages_selected = g_project->stages->length - 1;
		}
		sys_notify_on_next_frame(&tab_timeline_apply_stage_on_next_frame, g_project->stages->buffer[tab_stages_selected]);
	}
	g_ui->enabled = true;

	if (ui_menu_button(tr("Edit"), "", ICON_EDIT)) {
		tab_timeline_stage_edit_init = true;
		ui_box_show_custom(&tab_timeline_stage_edit_box_draw, 400, 430, NULL, true, tr("Edit Stage"));
	}
}

static f32 tab_timeline_clip_bottom = 0.0f;

static bool tab_timeline_input_in_rect(f32 x, f32 y, f32 w, f32 h) {
	if (g_ui->scissor && (g_ui->input_y < g_ui->_window_y + g_ui->window_header_h || g_ui->input_y >= g_ui->_window_y + tab_timeline_clip_bottom)) {
		return false;
	}
	if (g_ui->current_window->scroll_enabled && g_ui->input_x >= g_ui->_window_x + g_ui->_window_w - UI_SCROLL_W()) {
		return false;
	}
	return g_ui->input_x > g_ui->_window_x + x && g_ui->input_x < g_ui->_window_x + x + w && g_ui->input_y > g_ui->_window_y + y &&
	       g_ui->input_y < g_ui->_window_y + y + h;
}

static bool tab_timeline_button(i32 id, bool hover) {
	if (hover && g_ui->input_started) {
		tab_timeline_pressed_id = id;
	}
	return hover && g_ui->input_released && tab_timeline_pressed_id == id;
}

static void tab_timeline_draw_faded_cells(i32 from, i32 to, f32 start_x, f32 row_y, f32 frame_w, i32 strip_h, u32 base_col, u32 bright_col) {
	for (i32 i = from; i < to; i++) {
		f32 x = start_x + (i - tab_timeline_scroll) * frame_w;
		if (x < start_x) {
			continue;
		}
		draw_set_color((i % 5 == 0) ? bright_col : base_col);
		ui_fade_color(0.35f);
		draw_filled_rect(x, row_y, frame_w - 1, strip_h - 1);
	}
}

typedef struct {
	i32  dir;
	i32  first_row;
	i32  prev_row;
	i32  prev_vis;
	i32  target_row;
	i32  target_vis;
	i32  vis_idx;
	bool found;
} tab_timeline_row_step_t;

static void tab_timeline_row_step_visit(tab_timeline_row_step_t *st, i32 r) {
	if (st->first_row < 0) {
		st->first_row = r;
	}
	if (st->found) {
		if (st->dir > 0 && st->target_row < 0) {
			st->target_row = r;
			st->target_vis = st->vis_idx;
		}
	}
	else if (r == tab_timeline_selected_row) {
		st->found = true;
		if (st->dir < 0 && st->prev_row >= 0) {
			st->target_row = st->prev_row;
			st->target_vis = st->prev_vis;
		}
	}
	st->prev_row = r;
	st->prev_vis = st->vis_idx;
	st->vis_idx++;
}

static i32 tab_timeline_step_row(stage_t *stage, i32 dir) {
	tab_timeline_row_step_t st = {
	    .dir        = dir,
	    .first_row  = -1,
	    .prev_row   = -1,
	    .prev_vis   = -1,
	    .target_row = -1,
	    .target_vis = -1,
	    .vis_idx    = 0,
	    .found      = false,
	};
	i32 row_count  = g_project->_->layers->length;
	i32 mesh_count = g_project->_->paint_objects->length;

	for (i32 ri = 0; g_config->tools != TOOLS_OBJECT && ri < row_count; ri++) {
		slot_layer_t *layer = g_project->_->layers->buffer[ri];
		if (string_array_index_of(stage->layers, layer->name) < 0) {
			continue;
		}
		tab_timeline_row_step_visit(&st, ri);
	}
	for (i32 mi = 0; mi <= mesh_count; mi++) {
		bool is_camera = mi == mesh_count;
		if (is_camera && tab_timeline_edit_stage != NULL) {
			continue;
		}
		mesh_object_t *mesh = is_camera ? NULL : g_project->_->paint_objects->buffer[mi];
		object_t      *obj  = is_camera ? scene_camera->base : mesh->base;
		if (!is_camera && string_array_index_of(stage->objects, obj->name) < 0) {
			continue;
		}
		tab_timeline_row_step_visit(&st, row_count + mi);
	}
	for (i32 ri = 0; ri < tab_timeline_rig_rows() && tab_timeline_edit_stage == NULL; ++ri) {
		tab_timeline_row_step_visit(&st, tab_timeline_bone_row0() + ri);
	}

	if (!st.found && st.first_row >= 0) {
		st.target_row = st.first_row;
		st.target_vis = 0;
	}
	if (st.target_row >= 0) {
		i32 rig, bone;
		if (tab_timeline_row_to_rig(st.target_row, &rig, &bone)) {
			tab_timeline_rig_select(rig, bone);
		}
		else {
			tab_timeline_selected_row = st.target_row;
		}
	}
	return st.target_vis;
}

void tab_timeline_draw(i32 *htab) {
	if (ui_tab(htab, tr("Timeline"), false, -1, false) && g_ui->_window_h > ui_statusbar_default_h * UI_SCALE()) {

		tab_timeline_init();
		i32 max_frames = tab_timeline_get_max_frames();

		bool in_focus     = g_ui->input_x > g_ui->_window_x && g_ui->input_x < g_ui->_window_x + g_ui->_window_w && g_ui->input_y > g_ui->_window_y &&
		                    g_ui->input_y < g_ui->_window_y + g_ui->_window_h;
		bool key_input    = in_focus && g_ui->input_enabled && !g_ui->is_typing && !g_ui->is_ctrl_down && !g_ui->is_alt_down;
		bool space_toggle = key_input && keyboard_started("space");
		bool key_left     = key_input && g_ui->is_key_pressed && g_ui->key_code == KEY_CODE_LEFT;
		bool key_right    = key_input && g_ui->is_key_pressed && g_ui->key_code == KEY_CODE_RIGHT;
		bool key_up       = key_input && g_ui->is_key_pressed && g_ui->key_code == KEY_CODE_UP;
		bool key_down     = key_input && g_ui->is_key_pressed && g_ui->key_code == KEY_CODE_DOWN;
		bool key_home     = key_input && g_ui->is_key_pressed && g_ui->key_code == KEY_CODE_HOME;
		bool key_end      = key_input && g_ui->is_key_pressed && g_ui->key_code == KEY_CODE_END;

		ui_begin_sticky();
		f32_array_t *row = f32_array_create_from_raw_tmp((f32[]){-64, -110, -100, -100, -40, -40, -40, -40, -60}, 9);
		ui_row(row);

		// Stage
		string_array_t *stage_names = string_array_create(0);
		for (i32 i = 0; i < g_project->stages->length; ++i) {
			string_array_push(stage_names, g_project->stages->buffer[i]->name);
		}

		if (ui_button(tr("Stage"), UI_ALIGN_CENTER, "")) {
			ui_menu_draw(&tab_timeline_draw_stage_menu, -1, -1);
		}

		ui_combo(&tab_stages_selected, stage_names, tr("Stage"), false, UI_ALIGN_LEFT, true);
		if (ui_item_changed() && tab_stages_selected < g_project->stages->length) {
			sys_notify_on_next_frame(&tab_timeline_apply_stage_on_next_frame, g_project->stages->buffer[tab_stages_selected]);
		}

		if (ui_icon_button(tr("Keyframe"), ICON_PLUS, UI_ALIGN_CENTER)) {
			i32 li = tab_timeline_selected_row;
			i32 rig, bone;
			if (tab_timeline_row_to_rig(li, &rig, &bone)) {
				rig_set_active(rig);
				if (bone >= 0) {
					rig_key(bone, tab_timeline_selected_frame);
				}
				else {
					rig_key_all(tab_timeline_selected_frame);
				}
			}
			else if (li < g_project->_->layers->length && slot_layer_is_layer(g_project->_->layers->buffer[li])) {
				tab_timeline_pending_kf_frame = tab_timeline_selected_frame;
				tab_timeline_pending_kf_layer = li;
				sys_notify_on_next_frame(&tab_timeline_add_keyframe_on_next_frame, NULL);
			}
			else if (li >= g_project->_->layers->length && li < tab_timeline_bone_row0()) {
				tab_timeline_pending_mesh_add_frame = tab_timeline_selected_frame;
				tab_timeline_pending_mesh_add_index = tab_timeline_row_to_mesh(li);
				sys_notify_on_next_frame(&tab_timeline_add_mesh_keyframe_on_next_frame, NULL);
			}
		}
		if (ui_icon_button(tr("Edit"), ICON_EDIT, UI_ALIGN_CENTER)) {
			ui_menu_draw(&tab_timeline_draw_edit, -1, -1);
		}

		if (tab_timeline_playing) {
			if (ui_icon_button(tr("Pause"), ICON_PAUSE, UI_ALIGN_CENTER) || space_toggle) {
				tab_timeline_playing          = false;
				g_ui->current_window->redraws = 2;
				if (space_toggle) {
					g_ui->is_key_pressed = false;
				}
			}
		}
		else {
			if (ui_icon_button(tr("Play"), ICON_PLAY, UI_ALIGN_CENTER) || space_toggle) {
				sys_notify_on_next_frame(&tab_timeline_play_on_next_frame, NULL);
				g_ui->current_window->redraws = 2;
				if (space_toggle) {
					g_ui->is_key_pressed = false;
				}
			}
		}
		if (ui_icon_button(tr("Stop"), ICON_STOP, UI_ALIGN_CENTER) || key_home) {
			tab_timeline_playing        = false;
			tab_timeline_selected_frame = 0;
			tab_timeline_scroll         = 0;
			if (key_home) {
				g_ui->is_key_pressed          = false;
				g_ui->current_window->redraws = 2;
			}
		}
		if (key_end) {
			tab_timeline_playing          = false;
			tab_timeline_selected_frame   = max_frames > 0 ? max_frames - 1 : 0;
			tab_timeline_play_time        = sys_time() - (f64)tab_timeline_selected_frame / tab_timeline_frame_rate;
			g_ui->is_key_pressed          = false;
			g_ui->current_window->redraws = 2;
		}
		if (ui_icon_button(tr("Previous"), ICON_CHEVRON_LEFT, UI_ALIGN_CENTER) || key_left) {
			if (tab_timeline_selected_frame > 0) {
				tab_timeline_selected_frame--;
				tab_timeline_play_time = sys_time() - (f64)tab_timeline_selected_frame / tab_timeline_frame_rate;
			}
			if (key_left) {
				g_ui->is_key_pressed          = false;
				g_ui->current_window->redraws = 2;
			}
		}
		if (ui_icon_button(tr("Next"), ICON_CHEVRON_RIGHT, UI_ALIGN_CENTER) || key_right) {
			if (tab_timeline_selected_frame < max_frames - 1) {
				tab_timeline_selected_frame++;
				tab_timeline_play_time = sys_time() - (f64)tab_timeline_selected_frame / tab_timeline_frame_rate;
			}
			if (key_right) {
				g_ui->is_key_pressed          = false;
				g_ui->current_window->redraws = 2;
			}
		}
		g_ui->enabled = false;
		ui_text(i32_to_string(tab_timeline_selected_frame), UI_ALIGN_CENTER, 0x00000000);
		g_ui->enabled = true;
		ui_end_sticky();

		f32 layer_name_w = 120.0f * UI_SCALE(); // Eye, icon, name
		f32 frame_w      = 16.0f * UI_SCALE();
		f32 start_x      = g_ui->_x + layer_name_w;
		f32 start_y      = g_ui->_y;
		i32 font_h       = draw_font_height(g_font, g_ui->font_size);
		i32 strip_h      = (i32)(g_theme->ELEMENT_H * UI_SCALE());
		f32 scrollbar_h  = math_floor(8.0f * UI_SCALE());
		f32 scrollbar_y  = g_ui->_window_h - scrollbar_h;
		f32 track_w      = math_max(0.0f, g_ui->_w - layer_name_w);
		i32 visible      = (i32)(track_w / frame_w);
		i32 max_scroll   = math_max(max_frames - visible, 0);
		if (key_left || key_right || key_end) {
			if (tab_timeline_selected_frame < tab_timeline_scroll) {
				tab_timeline_scroll = tab_timeline_selected_frame;
			}
			else if (visible > 0 && tab_timeline_selected_frame >= tab_timeline_scroll + visible) {
				tab_timeline_scroll = tab_timeline_selected_frame - visible + 1;
			}
		}
		tab_timeline_scroll = (i32)math_min(math_max(tab_timeline_scroll, 0), max_scroll);

		stage_t *stage = tab_stages_get_stage();
		if (key_up || key_down) {
			g_ui->is_key_pressed          = false;
			g_ui->current_window->redraws = 2;
			i32 target_vis                = tab_timeline_step_row(stage, key_up ? -1 : 1);
			if (target_vis >= 0) {
				f32 row_top = start_y + font_h + 2 + target_vis * strip_h;
				f32 vis_top = target_vis == 0 ? start_y : row_top;
				if (vis_top < g_ui->window_header_h) {
					f32 dy = g_ui->window_header_h - vis_top;
					g_ui->current_window->scroll_offset += dy;
					if (g_ui->current_window->scroll_offset > 0.0f) {
						dy -= g_ui->current_window->scroll_offset;
						g_ui->current_window->scroll_offset = 0.0f;
					}
					start_y += dy;
				}
				else if (row_top + strip_h > scrollbar_y) {
					f32 dy = row_top + strip_h - scrollbar_y;
					g_ui->current_window->scroll_offset -= dy;
					start_y -= dy;
				}
			}
		}

		i32 clip_y               = (i32)g_ui->window_header_h;
		tab_timeline_clip_bottom = scrollbar_y;
		draw_scissor(0, clip_y, g_ui->_window_w, math_max(0, (i32)scrollbar_y - clip_y));

		// Frame number labels every 5 frames
		draw_set_color(g_theme->LABEL_COL);
		i32 label_start = (tab_timeline_scroll / 5) * 5;
		for (i32 i = label_start; i < tab_timeline_scroll + visible + 1 && i < max_frames; i += 5) {
			f32 lx = start_x + (i - tab_timeline_scroll) * frame_w;
			if (lx < start_x) {
				continue;
			}
			char *label   = i32_to_string(i);
			f32   label_w = draw_string_width(g_font, g_ui->font_size, label);
			draw_string(label, lx + (frame_w - label_w) / 2.0f, start_y);
		}

		u32 base_col        = g_theme->BUTTON_COL;
		u32 bright_col      = base_col + 0x00101010;
		u32 sel_col         = g_theme->HIGHLIGHT_COL;
		i32 row_count       = g_project->_->layers->length;
		i32 col_end         = tab_timeline_scroll + visible + 1;
		i32 empty_col_start = tab_timeline_scroll > max_frames ? tab_timeline_scroll : max_frames;

		gpu_texture_t *icons     = resource_get("icons.k");
		f32            icon_size = strip_h - 2;
		f32            eye_size  = 18.0f * UI_SCALE();

		i32 vis_row = 0;
		for (i32 ri = 0; g_config->tools != TOOLS_OBJECT && ri < row_count; ri++) {
			slot_layer_t *layer = g_project->_->layers->buffer[ri];
			if (string_array_index_of(stage->layers, layer->name) < 0) {
				continue;
			}
			f32 row_y = start_y + font_h + 2 + vis_row * strip_h;
			if (row_y + strip_h < clip_y || row_y > scrollbar_y) {
				vis_row++;
				continue;
			}
			f32 icon_y = row_y + (strip_h - icon_size) / 2.0f;

			// Eye icon
			rect_t *eye   = resource_tile18(icons, layer->visible ? ICON18_EYE_ON : ICON18_EYE_OFF);
			f32     eye_y = row_y + (strip_h - eye_size) / 2.0f;
			draw_set_color(g_theme->HOVER_COL + 0x00282828);
			draw_scaled_sub_image(icons, eye->x, eye->y, eye->w, eye->h, g_ui->_x, eye_y, eye_size, eye_size);
			bool eye_hover = !tab_timeline_scrolling && tab_timeline_input_in_rect(g_ui->_x, row_y, eye_size, strip_h);
			if (tab_timeline_button(ri * 2, eye_hover)) {
				layer->visible = !layer->visible;
				make_material_parse_mesh_material();
				g_context->ddirty = 2;
			}

			rect_t *rect = resource_tile50(icons, ICON_LAYERS);
			draw_set_color(g_theme->LABEL_COL);
			draw_scaled_sub_image(icons, rect->x, rect->y, rect->w, rect->h, g_ui->_x + eye_size + 4, icon_y, icon_size, icon_size);
			draw_set_color(g_theme->LABEL_COL);
			draw_string(layer->name, g_ui->_x + eye_size + icon_size + 6, row_y + (strip_h - font_h) / 2.0f);

			for (i32 i = tab_timeline_scroll; i < tab_timeline_scroll + visible + 1 && i < max_frames; i++) {
				f32 x = start_x + (i - tab_timeline_scroll) * frame_w;
				if (x < start_x) {
					continue;
				}
				bool selected = i == tab_timeline_selected_frame && ri == tab_timeline_selected_row;
				u32  col      = selected ? sel_col : (i % 5 == 0) ? bright_col : base_col;

				draw_set_color(col);
				draw_filled_rect(x, row_y, frame_w - 1, strip_h - 1);

				if (tab_timeline_has_script(ri, i)) {
					draw_set_color(sel_col);
					draw_rect(x + 1, row_y + 1, frame_w - 2, strip_h - 2, 1 * UI_SCALE());
				}

				if (tab_timeline_keyframes != NULL && tab_timeline_find_keyframe(i, ri) >= 0) {
					draw_set_color(g_theme->LABEL_COL);
					draw_filled_circle(x + frame_w / 2.0f, row_y + strip_h / 2.0f, 3.0f * UI_SCALE(), 12);
				}

				bool in_cell = !tab_timeline_scrolling && tab_timeline_input_in_rect(x, row_y, frame_w, strip_h);
				if (in_cell && g_ui->input_started) {
					f64  now          = sys_time();
					bool double_click = now - tab_timeline_last_click_time < 0.3 && tab_timeline_last_click_frame == i && tab_timeline_last_click_row == ri;
					tab_timeline_last_click_time  = now;
					tab_timeline_last_click_frame = i;
					tab_timeline_last_click_row   = ri;
					if (double_click) {
						tab_timeline_edit_script(ri, i);
					}
				}
				if (in_cell && g_ui->input_down) {
					tab_timeline_selected_frame = i;
					tab_timeline_selected_row   = ri;
					tab_timeline_play_time      = sys_time() - (f64)i / tab_timeline_frame_rate;
				}
				if (in_cell && g_ui->input_released_r) {
					tab_timeline_selected_frame = i;
					tab_timeline_selected_row   = ri;
					ui_menu_draw(&tab_timeline_draw_frame_context_menu, -1, -1);
				}
			}
			tab_timeline_draw_faded_cells(empty_col_start, col_end, start_x, row_y, frame_w, strip_h, base_col, bright_col);
			vis_row++;
		}

		i32 mesh_count = g_project->_->paint_objects->length;
		for (i32 mi = 0; mi <= mesh_count; mi++) { // Camera row last
			bool is_camera = mi == mesh_count;
			if (is_camera && tab_timeline_edit_stage != NULL)
				continue;
			mesh_object_t *mesh = is_camera ? NULL : g_project->_->paint_objects->buffer[mi];
			object_t      *obj  = is_camera ? scene_camera->base : mesh->base;
			i32            kmi  = is_camera ? TAB_TIMELINE_CAMERA : mi;
			i32            ri   = row_count + mi;
			if (!is_camera && string_array_index_of(stage->objects, obj->name) < 0) {
				continue;
			}
			f32 row_y = start_y + font_h + 2 + vis_row * strip_h;
			if (row_y + strip_h < clip_y || row_y > scrollbar_y) {
				vis_row++;
				continue;
			}
			f32 icon_y = row_y + (strip_h - icon_size) / 2.0f;

			// Eye icon
			{
				bool    visible = is_camera ? tab_timeline_camera_enabled() : obj->visible;
				rect_t *eye     = resource_tile18(icons, visible ? ICON18_EYE_ON : ICON18_EYE_OFF);
				f32     eye_y   = row_y + (strip_h - eye_size) / 2.0f;
				draw_set_color(g_theme->HOVER_COL + 0x00282828);
				draw_scaled_sub_image(icons, eye->x, eye->y, eye->w, eye->h, g_ui->_x, eye_y, eye_size, eye_size);
				bool eye_hover = !tab_timeline_scrolling && tab_timeline_input_in_rect(g_ui->_x, row_y, eye_size, strip_h);
				if (tab_timeline_button(ri * 2, eye_hover)) {
					if (is_camera) {
						*tab_timeline_camera_enabled_handle() = !visible;
						if (!visible) {
							tab_timeline_load_camera(tab_timeline_selected_frame);
						}
					}
					else {
						obj->visible = !visible;
						tab_stages_apply_visible(mesh);
					}
				}
			}

			rect_t *rect = resource_tile50(icons, is_camera ? ICON_CAMERA : ICON_CUBE);
			draw_set_color(g_theme->LABEL_COL);
			draw_scaled_sub_image(icons, rect->x, rect->y, rect->w, rect->h, g_ui->_x + eye_size + 4, icon_y, icon_size, icon_size);
			draw_set_color(g_theme->LABEL_COL);
			draw_string(obj->name, g_ui->_x + eye_size + icon_size + 6, row_y + (strip_h - font_h) / 2.0f);
			f32 name_x = g_ui->_x + eye_size + icon_size + 6;
			if (!is_camera && tab_timeline_edit_stage == NULL && !tab_timeline_scrolling) {
				bool label_hover = tab_timeline_input_in_rect(name_x, row_y, start_x - name_x, strip_h);
				if (tab_timeline_button(ri * 2 + 1, label_hover)) {
					tab_timeline_edit_mesh(mesh);
				}
			}

			for (i32 i = tab_timeline_scroll; i < tab_timeline_scroll + visible + 1 && i < max_frames; i++) {
				f32 x = start_x + (i - tab_timeline_scroll) * frame_w;
				if (x < start_x) {
					continue;
				}
				bool selected = i == tab_timeline_selected_frame && ri == tab_timeline_selected_row;
				u32  col      = selected ? sel_col : (i % 5 == 0) ? bright_col : base_col;

				draw_set_color(col);
				draw_filled_rect(x, row_y, frame_w - 1, strip_h - 1);

				if (tab_timeline_has_script(ri, i)) {
					draw_set_color(sel_col);
					draw_rect(x, row_y, frame_w - 1, strip_h - 1, 1 * UI_SCALE());
				}

				bool has_kf = tab_timeline_find_mesh_keyframe(i, kmi) >= 0;
				if (has_kf) {
					draw_set_color(g_theme->LABEL_COL);
					draw_filled_circle(x + frame_w / 2.0f, row_y + strip_h / 2.0f, 3.0f * UI_SCALE(), 12);
				}

				bool in_cell = !tab_timeline_scrolling && tab_timeline_input_in_rect(x, row_y, frame_w, strip_h);
				if (in_cell && g_ui->input_started) {
					f64  now          = sys_time();
					bool double_click = now - tab_timeline_last_click_time < 0.3 && tab_timeline_last_click_frame == i && tab_timeline_last_click_row == ri;
					tab_timeline_last_click_time  = now;
					tab_timeline_last_click_frame = i;
					tab_timeline_last_click_row   = ri;
					if (double_click) {
						tab_timeline_edit_script(ri, i);
					}
				}
				if (in_cell && g_ui->input_down) {
					tab_timeline_selected_frame = i;
					tab_timeline_selected_row   = ri;
					tab_timeline_play_time      = sys_time() - (f64)i / tab_timeline_frame_rate;
				}
				if (in_cell && g_ui->input_released_r) {
					tab_timeline_selected_frame = i;
					tab_timeline_selected_row   = ri;
					ui_menu_draw(&tab_timeline_draw_frame_context_menu, -1, -1);
				}
			}
			tab_timeline_draw_faded_cells(empty_col_start, col_end, start_x, row_y, frame_w, strip_h, base_col, bright_col);
			vis_row++;
		}

		// Rigs, a header row then the bones of each
		i32 rig_rows  = tab_timeline_edit_stage == NULL ? tab_timeline_rig_rows() : 0;
		i32 bone_row0 = tab_timeline_bone_row0();
		i32 col_limit = tab_timeline_scroll + visible + 1;
		if (col_limit > max_frames) {
			col_limit = max_frames;
		}
		i32   col_span    = col_limit > tab_timeline_scroll ? col_limit - tab_timeline_scroll : 0;
		bool *header_keys = col_span > 0 ? malloc(sizeof(bool) * (size_t)col_span) : NULL;
		for (i32 ri = 0; ri < rig_rows; ++ri) {
			f32 row_y = start_y + font_h + 2 + vis_row * strip_h;
			if (row_y + strip_h < clip_y || row_y > scrollbar_y) {
				vis_row++;
				continue;
			}
			i32 row = bone_row0 + ri;
			i32 rig, b;
			tab_timeline_row_to_rig(row, &rig, &b);
			f32 icon_y = row_y + (strip_h - icon_size) / 2.0f;
			i32 depth  = b >= 0 ? 1 : 0;
			for (i32 p = rig_at_bone_parent(rig, b); p >= 0 && depth < 8; p = rig_at_bone_parent(rig, p)) {
				depth++;
			}
			bool    active = rig == rig_get_active() && b == rig_selected();
			f32     indent = depth * 6.0f * UI_SCALE();
			rect_t *rect   = resource_tile50(icons, b >= 0 ? ICON_LINK : ICON_MOVE);
			draw_set_color(active ? g_theme->HIGHLIGHT_COL : g_theme->LABEL_COL);
			draw_scaled_sub_image(icons, rect->x, rect->y, rect->w, rect->h, g_ui->_x + eye_size + 4 + indent, icon_y, icon_size, icon_size);
			draw_set_color(g_theme->LABEL_COL);
			draw_string(b >= 0 ? rig_at_bone_name(rig, b) : rig_name(rig), g_ui->_x + eye_size + icon_size + 6 + indent, row_y + (strip_h - font_h) / 2.0f);
			if (!tab_timeline_scrolling) {
				bool label_hover = tab_timeline_input_in_rect(g_ui->_x, row_y, start_x - g_ui->_x, strip_h);
				if (tab_timeline_button(row * 2 + 1, label_hover)) {
					tab_timeline_rig_select(rig, b);
					if (b >= 0) {
						tab_timeline_bone_box_show();
					}
					else {
						tab_timeline_rig_box_show();
					}
				}
			}

			if (b < 0 && header_keys != NULL) {
				rig_at_header_keys(rig, tab_timeline_scroll, col_span, header_keys);
			}
			for (i32 i = tab_timeline_scroll; i < col_limit; i++) {
				f32 x = start_x + (i - tab_timeline_scroll) * frame_w;
				if (x < start_x) {
					continue;
				}
				bool selected = i == tab_timeline_selected_frame && row == tab_timeline_selected_row;
				u32  col      = selected ? sel_col : (i % 5 == 0) ? bright_col : base_col;
				draw_set_color(col);
				draw_filled_rect(x, row_y, frame_w - 1, strip_h - 1);

				if (tab_timeline_has_script(row, i)) {
					draw_set_color(sel_col);
					draw_rect(x, row_y, frame_w - 1, strip_h - 1, 1 * UI_SCALE());
				}
				bool has_key = b >= 0 ? rig_at_key_exists(rig, b, i) : (header_keys != NULL && header_keys[i - tab_timeline_scroll]);
				if (has_key) {
					// The header row shows the frames where any bone is keyed
					draw_set_color(g_theme->LABEL_COL);
					draw_filled_circle(x + frame_w / 2.0f, row_y + strip_h / 2.0f, (b >= 0 ? 3.0f : 2.0f) * UI_SCALE(), 12);
				}

				bool in_cell = !tab_timeline_scrolling && tab_timeline_input_in_rect(x, row_y, frame_w, strip_h);
				if (in_cell && g_ui->input_down) {
					tab_timeline_selected_frame = i;
					tab_timeline_rig_select(rig, b);
					tab_timeline_play_time = sys_time() - (f64)i / tab_timeline_frame_rate;
				}
				if (in_cell && g_ui->input_released_r) {
					tab_timeline_selected_frame = i;
					tab_timeline_rig_select(rig, b);
					ui_menu_draw(&tab_timeline_draw_frame_context_menu, -1, -1);
				}
			}
			tab_timeline_draw_faded_cells(empty_col_start, col_end, start_x, row_y, frame_w, strip_h, base_col, bright_col);
			vis_row++;
		}
		free(header_keys);

		f32 rows_end_y = start_y + font_h + 2 + vis_row * strip_h;
		for (f32 row_y = rows_end_y; strip_h > 0 && row_y < scrollbar_y; row_y += strip_h) {
			tab_timeline_draw_faded_cells(tab_timeline_scroll, col_end, start_x, row_y, frame_w, strip_h, base_col, bright_col);
		}

		// Sticky horizontal scrollbar at bottom
		draw_scissor(0, clip_y, g_ui->_window_w, math_max(0, g_ui->_window_h - clip_y));
		tab_timeline_clip_bottom = g_ui->_window_h;

		f32 handle_w = max_frames > 0 ? math_min(track_w, track_w * (f32)visible / max_frames) : track_w;
		f32 handle_x = start_x + (max_scroll > 0 ? tab_timeline_scroll * (track_w - handle_w) / max_scroll : 0);

		draw_set_color(base_darker(g_theme->BUTTON_COL, 0x00101010));
		draw_filled_rect(start_x, scrollbar_y, track_w, scrollbar_h);
		draw_set_color(g_theme->BUTTON_COL + 0x00202020);
		draw_filled_rect(handle_x, scrollbar_y, handle_w, scrollbar_h);
		draw_flush();

		if (g_ui->input_started && tab_timeline_input_in_rect(start_x, scrollbar_y, track_w, scrollbar_h)) {
			tab_timeline_scrolling     = true;
			tab_timeline_scroll_drag_x = g_ui->input_x;
			tab_timeline_scroll_drag_v = tab_timeline_scroll;
		}
		if (g_ui->input_released || !g_ui->input_down) {
			tab_timeline_scrolling  = false;
			tab_timeline_pressed_id = -1;
		}
		if (tab_timeline_scrolling && g_ui->input_down && max_scroll > 0 && track_w > handle_w) {
			f32 delta           = g_ui->input_x - tab_timeline_scroll_drag_x;
			tab_timeline_scroll = (i32)(tab_timeline_scroll_drag_v + delta * max_scroll / (track_w - handle_w));
			tab_timeline_scroll = (i32)math_min(math_max(tab_timeline_scroll, 0), max_scroll);
		}
		if (tab_timeline_scrolling) {
			g_ui->current_window->redraws = 2;
		}

		// Delete keyframe / script
		if (in_focus && g_ui->is_delete_down && tab_timeline_can_delete()) {
			g_ui->is_delete_down = false;
			tab_timeline_delete_selected();
		}

		// Select frame
		if (tab_timeline_selected_frame != tab_timeline_last_frame) {
			tab_timeline_pending_from = tab_timeline_last_frame;
			tab_timeline_pending_to   = tab_timeline_selected_frame;
			tab_timeline_last_frame   = tab_timeline_selected_frame;
			sys_notify_on_next_frame(&tab_timeline_frame_change_on_next_frame, NULL);
		}

		draw_set_color(0xffffffff);
		g_ui->_y = rows_end_y + scrollbar_h;
	}
}
