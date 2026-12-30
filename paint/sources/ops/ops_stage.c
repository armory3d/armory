
#include "../global.h"

int             tab_stages_selected = 0;
static stage_t *tab_stages_last     = NULL;

stage_t *tab_stages_create_stage(char *name) {
	stage_t *s         = calloc(1, sizeof(stage_t));
	s->name            = name;
	s->objects         = string_array_create(0);
	s->layers          = string_array_create(0);
	s->hidden          = string_array_create(0);
	s->render_hidden   = string_array_create(0);
	s->frame_count     = 200;
	s->envmap_strength = 1.0;
	return s;
}

static void tab_stages_populate(stage_t *s) {
	if (s->objects == NULL) {
		s->objects = string_array_create(0);
	}
	if (s->hidden == NULL) {
		s->hidden = string_array_create(0);
	}
	if (s->render_hidden == NULL) {
		s->render_hidden = string_array_create(0);
	}
	if (s->layers == NULL) {
		s->layers = string_array_create(0);
	}
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *o = g_project->_->paint_objects->buffer[i];
		string_array_push(s->objects, o->base->name);
		if (!o->base->visible) {
			string_array_push(s->hidden, o->base->name);
		}
	}
	for (i32 i = 0; i < g_project->_->layers->length; ++i) {
		string_array_push(s->layers, g_project->_->layers->buffer[i]->name);
	}
}

void tab_stages_init() {
	if (g_project->stages != NULL && g_project->stages->length > 0) {
		if (g_project->stages->buffer[0]->objects == NULL) {
			tab_stages_populate(g_project->stages->buffer[0]);
		}
		return;
	}
	stage_t *s = tab_stages_create_stage("Stage 1");
	s->envmap =
	    scene_world != NULL && scene_world->envmap != NULL && !ops_render_is_default_envmap(scene_world->envmap) ? string_copy(scene_world->envmap) : NULL;
	s->envmap_angle    = g_context->envmap_angle;
	s->envmap_strength = scene_world != NULL ? scene_world->strength : 1.0;
	tab_stages_populate(s);
	g_project->stages = any_array_create_from_raw((void *[]){}, 0);
	any_array_push(g_project->stages, s);
	tab_stages_selected = 0;
	tab_stages_last     = s;
}

bool tab_stages_is_hidden(stage_t *stage, char *name) {
	return stage->hidden != NULL && string_array_index_of(stage->hidden, name) >= 0;
}

void tab_stages_set_hidden(stage_t *stage, char *name, bool hidden) {
	if (stage->hidden == NULL) {
		stage->hidden = string_array_create(0);
	}
	i32 idx = string_array_index_of(stage->hidden, name);
	if (hidden && idx < 0) {
		string_array_push(stage->hidden, name);
	}
	else if (!hidden && idx >= 0) {
		array_splice(stage->hidden, idx, 1);
	}
}

bool tab_stages_is_render_hidden(stage_t *stage, char *name) {
	return stage->render_hidden != NULL && string_array_index_of(stage->render_hidden, name) >= 0;
}

void tab_stages_set_render_hidden(stage_t *stage, char *name, bool hidden) {
	if (stage->render_hidden == NULL) {
		stage->render_hidden = string_array_create(0);
	}
	i32 idx = string_array_index_of(stage->render_hidden, name);
	if (hidden && idx < 0) {
		string_array_push(stage->render_hidden, name);
	}
	else if (!hidden && idx >= 0) {
		array_splice(stage->render_hidden, idx, 1);
	}
}

stage_t *tab_stages_get_stage() {
	if (tab_stages_selected < 0 || tab_stages_selected >= g_project->stages->length) {
		tab_stages_selected = 0;
	}
	return g_project->stages->buffer[tab_stages_selected];
}

static gpu_texture_t *tab_stages_find_envmap_image(char *path) {
	if (path == NULL) {
		return NULL;
	}
	gpu_texture_t *image = any_map_get(data_cached_textures, path);
	if (image != NULL) {
		return image;
	}
	char *norm = path_normalize(path);
	for (i32 i = 0; i < g_project->_->assets->length; ++i) {
		asset_t *a = g_project->_->assets->buffer[i];
		if (a->file != NULL && (string_equals(a->file, path) || string_equals(path_normalize(a->file), norm))) {
			image = project_get_image(a);
			if (image != NULL) {
				return image;
			}
		}
	}
	if (iron_file_exists(path)) {
		return data_get_texture(path);
	}
	return NULL;
}

static void tab_stages_apply_envmap(stage_t *stage) {
	if (tab_stages_last != NULL && tab_stages_last != stage && array_index_of(g_project->stages, tab_stages_last) >= 0) {
		tab_stages_last->envmap_angle    = g_context->envmap_angle;
		tab_stages_last->envmap_strength = scene_world->strength;
	}
	tab_stages_last = stage;

	f32 strength = stage->envmap_strength;
	if (stage->envmap != NULL) {
		if (scene_world->envmap == NULL || !string_equals(scene_world->envmap, stage->envmap)) {
			gpu_texture_t *image = tab_stages_find_envmap_image(stage->envmap);
			if (image != NULL) {
				gpu_texture_t *current = _draw_current;
				bool           in_use  = gpu_in_use;
				if (in_use) {
					draw_end();
				}
				import_envmap_run(stage->envmap, image);
				if (in_use) {
					draw_begin(current, false, 0);
				}
			}
			else {
				stage->envmap = NULL;
			}
		}
	}
	if (stage->envmap == NULL && !ops_render_is_default_envmap(scene_world->envmap)) {
		g_context->saved_envmap          = NULL;
		g_context->envmap_loaded         = false;
		scene_world->_->envmap           = g_context->empty_envmap;
		scene_world->envmap              = ops_render_default_envmap_name;
		g_context->show_envmap           = false;
		scene_world->_->radiance         = g_context->default_radiance;
		scene_world->_->radiance_mipmaps = g_context->default_radiance_mipmaps;
		scene_world->_->irradiance       = g_context->default_irradiance;
		render_path_raytrace_last_envmap = NULL;
	}
	stage->envmap_strength  = strength;
	scene_world->strength   = strength;
	g_context->envmap_angle = stage->envmap_angle;
}

void tab_stages_apply_visibility(stage_t *stage, bool render) {
#ifndef IS_EDITOR
	render = false;
#endif
	mesh_object_t_array_t *visibles = any_array_create_from_raw((void *[]){}, 0);
	for (i32 i = 0; i < g_project->_->paint_objects->length; ++i) {
		mesh_object_t *p = g_project->_->paint_objects->buffer[i];
		bool           h = render ? tab_stages_is_render_hidden(stage, p->base->name) : tab_stages_is_hidden(stage, p->base->name);
		p->base->visible = string_array_index_of(stage->objects, p->base->name) >= 0 && !h;
		if (p->base->visible) {
			any_array_push(visibles, p);
		}
	}
	ops_mesh_merge(visibles);
	array_delete(visibles);
	nodes_mesh_request_refresh();
	render_path_raytrace_ready = false;
	g_context->ddirty          = 2;
}

void tab_stages_apply(stage_t *stage) {
	tab_timeline_set_stage(stage);
	tab_stages_apply_envmap(stage);
	tab_stages_apply_visibility(stage, tab_timeline_capturing);
	ops_physics_apply_stage(stage);
}

void tab_stages_apply_visible(mesh_object_t *o) {
	tab_stages_set_hidden(tab_stages_get_stage(), o->base->name, !o->base->visible);
	if (tab_meshes_get_linked_override(o) >= 0) {
		render_path_raytrace_ready = false;
		g_context->ddirty          = 2;
		return;
	}
	ops_mesh_visibility_changed();
}

void tab_stages_add_object(char *name) {
	stage_t *stage = tab_stages_get_stage();
	if (string_array_index_of(stage->objects, name) < 0) {
		string_array_push(stage->objects, name);
	}
}

void tab_stages_add_layer(char *name) {
	stage_t *stage = tab_stages_get_stage();
	if (string_array_index_of(stage->layers, name) < 0) {
		string_array_push(stage->layers, name);
	}
}

void tab_stages_rename_object(char *old_name, char *new_name) {
	if (string_equals(old_name, new_name)) {
		return;
	}
	for (i32 i = 0; i < g_project->stages->length; ++i) {
		stage_t *s = g_project->stages->buffer[i];
		for (i32 j = 0; j < s->objects->length; ++j) {
			if (string_equals(s->objects->buffer[j], old_name)) {
				s->objects->buffer[j] = string_copy(new_name);
			}
		}
		for (i32 j = 0; s->hidden != NULL && j < s->hidden->length; ++j) {
			if (string_equals(s->hidden->buffer[j], old_name)) {
				s->hidden->buffer[j] = string_copy(new_name);
			}
		}
		for (i32 j = 0; s->render_hidden != NULL && j < s->render_hidden->length; ++j) {
			if (string_equals(s->render_hidden->buffer[j], old_name)) {
				s->render_hidden->buffer[j] = string_copy(new_name);
			}
		}
	}
}

void tab_stages_rename_layer(char *old_name, char *new_name) {
	if (string_equals(old_name, new_name)) {
		return;
	}
	for (i32 i = 0; i < g_project->stages->length; ++i) {
		stage_t *s = g_project->stages->buffer[i];
		for (i32 j = 0; j < s->layers->length; ++j) {
			if (string_equals(s->layers->buffer[j], old_name)) {
				s->layers->buffer[j] = string_copy(new_name);
			}
		}
	}
}

void tab_stages_prune() {
	for (i32 i = 0; i < g_project->stages->length; ++i) {
		stage_t *s = g_project->stages->buffer[i];

		for (i32 j = s->objects->length - 1; j >= 0; --j) {
			bool found = false;
			for (i32 k = 0; k < g_project->_->paint_objects->length; ++k) {
				if (string_equals(g_project->_->paint_objects->buffer[k]->base->name, s->objects->buffer[j])) {
					found = true;
					break;
				}
			}
			if (!found) {
				array_splice(s->objects, j, 1);
			}
		}

		for (i32 j = s->hidden != NULL ? s->hidden->length - 1 : -1; j >= 0; --j) {
			if (string_array_index_of(s->objects, s->hidden->buffer[j]) < 0) {
				array_splice(s->hidden, j, 1);
			}
		}

		for (i32 j = s->render_hidden != NULL ? s->render_hidden->length - 1 : -1; j >= 0; --j) {
			if (string_array_index_of(s->objects, s->render_hidden->buffer[j]) < 0) {
				array_splice(s->render_hidden, j, 1);
			}
		}

		for (i32 j = s->layers->length - 1; j >= 0; --j) {
			bool found = false;
			for (i32 k = 0; k < g_project->_->layers->length; ++k) {
				if (string_equals(g_project->_->layers->buffer[k]->name, s->layers->buffer[j])) {
					found = true;
					break;
				}
			}
			if (!found) {
				array_splice(s->layers, j, 1);
			}
		}
	}
}

static bool tab_stages_any_has_object(char *name) {
	for (i32 i = 0; i < g_project->stages->length; ++i) {
		if (string_array_index_of(g_project->stages->buffer[i]->objects, name) >= 0) {
			return true;
		}
	}
	return false;
}

static bool tab_stages_any_has_layer(char *name) {
	for (i32 i = 0; i < g_project->stages->length; ++i) {
		if (string_array_index_of(g_project->stages->buffer[i]->layers, name) >= 0) {
			return true;
		}
	}
	return false;
}

static bool tab_stages_layer_used(slot_layer_t *l) {
	// The layer or any of its children, masks or filters is in a stage
	for (i32 i = 0; i < g_project->_->layers->length; ++i) {
		slot_layer_t *c = g_project->_->layers->buffer[i];
		for (slot_layer_t *p = c; p != NULL; p = p->parent) {
			if (p == l) {
				if (tab_stages_any_has_layer(c->name)) {
					return true;
				}
				break;
			}
		}
	}
	return false;
}

void tab_stages_delete_unused() {
	// Deleting a layer takes its children along, start from the topmost unused one
	while (true) {
		slot_layer_t *unused = NULL;
		for (i32 i = 0; i < g_project->_->layers->length; ++i) {
			slot_layer_t *l = g_project->_->layers->buffer[i];
			if (!tab_stages_layer_used(l) && (l->parent == NULL || tab_stages_layer_used(l->parent)) && tab_layers_can_delete(l)) {
				unused = l;
				break;
			}
		}
		if (unused == NULL) {
			break;
		}
		tab_layers_delete_layer(unused);
	}

	mesh_object_t_array_t *objects = g_project->_->paint_objects;
	mesh_object_t_array_t *unused  = any_array_create_from_raw((void *[]){}, 0);
	for (i32 i = 0; i < objects->length; ++i) {
		if (!tab_stages_any_has_object(objects->buffer[i]->base->name)) {
			any_array_push(unused, objects->buffer[i]);
		}
	}
	// At least one mesh has to remain, keep the first one
	i32 first = unused->length == objects->length ? 1 : 0;
	for (i32 i = unused->length - 1; i >= first; --i) {
		tab_meshes_draw_context_menu_delete(unused->buffer[i]);
	}
	array_delete(unused);
}
