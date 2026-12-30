#include "../global.h"

#define FIRE_EMISSION_SCALE 1000.0f

// Elongated tapered streak along the velocity, as if motion-blurred over the camera shutter
static mesh_geo_t *mesh_fire_sparks(f32 *sparks, i32 count, f32 radius, f32 shutter, f32 radiance) {
	mesh_geo_t *g = ops_geo_create(count * 10, count * 48);
	for (i32 s = 0; s < count; ++s) {
		f32   *k   = &sparks[s * 7];
		vec4_t v   = {k[3], k[4], k[5], 0.0f};
		f32    len = vec4_len(v);
		vec4_t ax  = len > 1e-6f ? vec4_mult(v, 1.0f / len) : (vec4_t){0.0f, 0.0f, 1.0f, 0.0f};
		// Deterministic per-spark size & brightness variation from position/heat hash
		f32    var     = 0.60f + 0.75f * (f32)(((u32)(s * 2654435761u) >> 16) & 255u) / 255.0f;
		f32    r       = radius * var;
		f32    hl      = fmaxf(r * 2.5f, fminf(len * shutter * 0.5f, radius * 36.0f));
		f32    body    = hl * 0.68f;
		vec4_t t       = fabsf(ax.z) < 0.9f ? (vec4_t){0.0f, 0.0f, 1.0f, 0.0f} : (vec4_t){1.0f, 0.0f, 0.0f, 0.0f};
		vec4_t b0      = vec4_norm(vec4_cross(ax, t));
		vec4_t b1      = vec4_cross(ax, b0);
		vec4_t dir[10] = {
		    vec4_mult(ax, hl),
		    vec4_mult(ax, -hl),
		    vec4_add(vec4_mult(ax, body), vec4_mult(b0, r)),
		    vec4_add(vec4_mult(ax, body), vec4_mult(b1, r)),
		    vec4_add(vec4_mult(ax, body), vec4_mult(b0, -r)),
		    vec4_add(vec4_mult(ax, body), vec4_mult(b1, -r)),
		    vec4_add(vec4_mult(ax, -body), vec4_mult(b0, r)),
		    vec4_add(vec4_mult(ax, -body), vec4_mult(b1, r)),
		    vec4_add(vec4_mult(ax, -body), vec4_mult(b0, -r)),
		    vec4_add(vec4_mult(ax, -body), vec4_mult(b1, -r)),
		};
		f32 heat = fminf(fmaxf(k[6], 0.0f), 1.0f);
		f32 rad  = radiance * (0.75f + 0.5f * var);
		for (i32 i = 0; i < 10; ++i) {
			i32    vi          = s * 10 + i;
			vec4_t n           = vec4_norm(dir[i]);
			g->pos[vi * 3]     = k[0] + dir[i].x;
			g->pos[vi * 3 + 1] = k[1] + dir[i].y;
			g->pos[vi * 3 + 2] = k[2] + dir[i].z;
			g->nor[vi * 3]     = n.x;
			g->nor[vi * 3 + 1] = n.y;
			g->nor[vi * 3 + 2] = n.z;
			// Slightly hotter along the core, warm orange at the motion-blurred tips
			g->tex[vi * 2]     = i < 2 ? heat * 0.80f : heat;
			g->tex[vi * 2 + 1] = -fminf(fmaxf(rad / FIRE_EMISSION_SCALE, 2.0f / 32767.0f), 1.0f);
		}
		// Front cap (0 -> ring 2..5), middle quad barrel (ring 2..5 <-> ring 6..9), back cap (1 -> ring 6..9)
		i32 tris[48] = {
		    0, 2, 3, 0, 3, 4, 0, 4, 5, 0, 5, 2, 2, 6, 7, 2, 7, 3, 3, 7, 8, 3, 8, 4, 4, 8, 9, 4, 9, 5, 5, 9, 6, 5, 6, 2, 1, 7, 6, 1, 8, 7, 1, 9, 8, 1, 6, 9,
		};
		for (i32 i = 0; i < 48; ++i) {
			g->ind[s * 48 + i] = s * 10 + tris[i];
		}
	}
	return g;
}

mesh_geo_t *mesh_fire_node_eval(ui_node_t *node) {
	mesh_geo_t    *g = nodes_mesh_eval_input(node, 0);
	mesh_object_t *o = nodes_mesh_eval_object;
	if (g->index_count == 0 || o == NULL) {
		return g;
	}
	nodes_mesh_eval_reads_frame = true;

	physics_sim_t *grid;
	u8            *soot  = sim_world_gas(o->base->uid, node->id, &grid);
	u8            *flame = sim_world_flame(o->base->uid, node->id);
	if (soot == NULL || flame == NULL) {
		return g; // Not simulated yet
	}

	// Size of the fire, from the emitter in world space
	nodes_mesh_geo_transform(g, o->base->transform->world);
	f32 mn[3] = {1e9f, 1e9f, 1e9f}, mx[3] = {-1e9f, -1e9f, -1e9f};
	for (i32 i = 0; i < g->vertex_count; ++i) {
		for (i32 a = 0; a < 3; ++a) {
			mn[a] = fminf(mn[a], g->pos[i * 3 + a]);
			mx[a] = fmaxf(mx[a], g->pos[i * 3 + a]);
		}
	}
	f32 size = fmaxf(fmaxf(mx[0] - mn[0], fmaxf(mx[1] - mn[1], mx[2] - mn[2])), 1e-4f);
	ops_geo_free(g);

	// Glow of the flame per unit of distance at full heat, a core about the size of the emitter
	f32 intensity = math_max(0.0, nodes_mesh_value(node, 9));
	mesh_volume_set(o->base->uid, grid, soot, flame, intensity * 6.8f / size);

	bool skip        = mesh_volume_skip_surface(o);
	i32  spark_count = 0;
	f32 *sparks      = sim_world_sparks(o->base->uid, node->id, &spark_count);
	if (skip) {
		if (sparks != NULL && spark_count > 0) {
			f32 shutter = 1.15f / (f32)math_max(1, tab_timeline_get_frame_rate());
			g           = mesh_fire_sparks(sparks, spark_count, size * 0.0048f, shutter, intensity * 14.0f);
		}
		else {
			g = mesh_volume_proxy(mesh_volume_get(o->base->uid));
		}
	}
	else {
		g = mesh_volume_surface(grid, soot, flame);
		if (sparks != NULL && spark_count > 0) {
			f32 shutter = 1.15f / (f32)math_max(1, tab_timeline_get_frame_rate());
			g           = nodes_mesh_geo_join(g, mesh_fire_sparks(sparks, spark_count, size * 0.0048f, shutter, intensity * 14.0f));
		}
	}
	if (g->index_count == 0) {
		return g;
	}
	nodes_mesh_geo_transform(g, mat4_inv(o->base->transform->world));
	return skip ? g : nodes_mesh_geo_modify(g, node->type, 1.0);
}

void mesh_fire_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_mesh_modifier, _tr("Fire"), "MESH_FIRE", 0xff4982a0, "MESH");
	nodes_mesh_def_mesh(n);
	nodes_mesh_def_value(n, _tr("Resolution"), 48, 8, 128, 1);
	nodes_mesh_def_value(n, _tr("Buoyancy"), 8.0, 0.0, 20.0, 100);
	nodes_mesh_def_value(n, _tr("Vorticity"), 2.0, 0.0, 4.0, 100);
	nodes_mesh_def_value(n, _tr("Dissipation"), 0.5, 0.0, 2.0, 100);
	nodes_mesh_def_value(n, _tr("Emit Frames"), 250, 0, 250, 1);
	nodes_mesh_def_value(n, _tr("Seed"), 1, 0, 100, 1);
	nodes_mesh_def_value(n, _tr("Burn Rate"), 0.8, 0.1, 20.0, 100);
	nodes_mesh_def_value(n, _tr("Soot"), 0.5, 0.0, 2.0, 100);
	nodes_mesh_def_value(n, _tr("Intensity"), 1.0, 0.0, 10.0, 100);
	nodes_mesh_def_value(n, _tr("Sparks"), 20, 0, 200, 1);
	nodes_mesh_def_value(n, _tr("Spark Life"), 1.0, 0.1, 5.0, 100);
	nodes_mesh_def_value(n, _tr("Start Frame"), 0, 0, 10000, 1);
	nodes_mesh_def_value(n, _tr("Velocity"), 0, -50, 50, 100);
	any_map_set(nodes_mesh_node_evals, "MESH_FIRE", mesh_fire_node_eval);
}
