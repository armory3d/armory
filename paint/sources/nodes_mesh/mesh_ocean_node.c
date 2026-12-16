#include "../global.h"

// Cache upstream input geometry (e.g. subdivided ocean plane) when its node graph & input mesh are unchanged
static i32          ocean_cache_uid        = -1;
static i32          ocean_cache_node_id    = -1;
static u32          ocean_cache_hash       = 0;
static mesh_data_t *ocean_cache_input      = NULL;
static u32          ocean_cache_input_ver  = 0;
static mesh_geo_t  *ocean_cache_geo        = NULL;

static inline void ocean_sample_disp3(const f32 *d, i32 n, f32 u, f32 v, f32 *ox, f32 *oy, f32 *oz) {
	if (u < 0.0f || v < 0.0f || u > 1.0f || v > 1.0f) {
		*ox = 0.0f;
		*oy = 0.0f;
		*oz = 0.0f;
		return;
	}
	f32 fx = u * (f32)(n - 1);
	f32 fy = v * (f32)(n - 1);
	i32 x0 = (i32)fx;
	i32 y0 = (i32)fy;
	if (x0 > n - 2) {
		x0 = n - 2;
	}
	if (y0 > n - 2) {
		y0 = n - 2;
	}
	f32 tx  = fx - (f32)x0;
	f32 ty  = fy - (f32)y0;
	i32 i00 = (y0 * n + x0) * 4;
	i32 i10 = i00 + 4;
	i32 i01 = i00 + n * 4;
	i32 i11 = i01 + 4;

	f32 c0x = d[i00] + (d[i10] - d[i00]) * tx;
	f32 c1x = d[i01] + (d[i11] - d[i01]) * tx;
	*ox     = c0x + (c1x - c0x) * ty;

	f32 c0y = d[i00 + 1] + (d[i10 + 1] - d[i00 + 1]) * tx;
	f32 c1y = d[i01 + 1] + (d[i11 + 1] - d[i01 + 1]) * tx;
	*oy     = c0y + (c1y - c0y) * ty;

	f32 c0z = d[i00 + 2] + (d[i10 + 2] - d[i00 + 2]) * tx;
	f32 c1z = d[i01 + 2] + (d[i11 + 2] - d[i01 + 2]) * tx;
	*oz     = c0z + (c1z - c0z) * ty;
}

static mesh_geo_t *ocean_geo_clone(const mesh_geo_t *src) {
	mesh_geo_t *dst = ops_geo_create(src->vertex_count, src->index_count);
	if (src->vertex_count > 0) {
		memcpy(dst->pos, src->pos, (size_t)src->vertex_count * 3 * sizeof(f32));
		memcpy(dst->nor, src->nor, (size_t)src->vertex_count * 3 * sizeof(f32));
		memcpy(dst->tex, src->tex, (size_t)src->vertex_count * 2 * sizeof(f32));
	}
	if (src->index_count > 0) {
		memcpy(dst->ind, src->ind, (size_t)src->index_count * sizeof(u32));
	}
	return dst;
}

mesh_geo_t *mesh_ocean_node_eval(ui_node_t *node) {
	mesh_object_t *o    = nodes_mesh_eval_object;
	mesh_nodes_t  *slot = nodes_mesh_eval_slot;
	mesh_data_t   *inp  = slot != NULL ? slot->input : NULL;
	u32            iver = (inp != NULL && inp->_ != NULL && inp->_->vertex_buffer != NULL) ? inp->_->vertex_buffer->version : 0;

	mesh_geo_t *g = NULL;
	if (o != NULL && slot != NULL && ocean_cache_geo != NULL && ocean_cache_uid == o->base->uid && ocean_cache_node_id == node->id &&
	    ocean_cache_hash == slot->hash && ocean_cache_input == inp && ocean_cache_input_ver == iver) {
		g = ocean_geo_clone(ocean_cache_geo);
	}
	else {
		bool prev_reads = nodes_mesh_eval_reads_frame;
		g               = nodes_mesh_eval_input(node, 0);
		if (o != NULL && slot != NULL && !nodes_mesh_eval_reads_frame && !prev_reads && g->index_count > 0) {
			if (ocean_cache_geo != NULL) {
				ops_geo_free(ocean_cache_geo);
			}
			ocean_cache_geo       = ocean_geo_clone(g);
			ocean_cache_uid       = o->base->uid;
			ocean_cache_node_id   = node->id;
			ocean_cache_hash      = slot->hash;
			ocean_cache_input     = inp;
			ocean_cache_input_ver = iver;
		}
	}
	if (g->index_count == 0 || o == NULL) {
		return g;
	}
	nodes_mesh_eval_reads_frame = true;

	physics_ocean_t *ocean = sim_world_ocean(o->base->uid, node->id);
	if (ocean == NULL) {
		return g; // Not simulated yet
	}

	mat4_t world = o->base->transform->world;
	mat4_t inv   = mat4_inv(world);
	nodes_mesh_geo_transform(g, world);

	const f32 *disp_buf = ocean->disp;
	i32        phys_res = ocean->phys_res;
	f32        min_x    = ocean->min_x;
	f32        min_y    = ocean->min_y;
	f32        size_x   = ocean->size_x;
	f32        size_y   = ocean->size_y;
	f32        inv_sx   = 1.0f / size_x;
	f32        inv_sy   = 1.0f / size_y;
	f32        max_x    = min_x + size_x;
	f32        max_y    = min_y + size_y;
	f32        ex       = size_x / (f32)math_max(phys_res - 1, 1);
	f32        ey       = size_y / (f32)math_max(phys_res - 1, 1);
	bool       has_disp = disp_buf != NULL && phys_res >= 2;

	for (i32 i = 0; i < g->vertex_count; ++i) {
		f32 x = g->pos[i * 3];
		f32 y = g->pos[i * 3 + 1];
		f32 z = g->pos[i * 3 + 2];

		f32 u_raw = (x - min_x) * inv_sx;
		f32 v_raw = (y - min_y) * inv_sy;
		f32 u     = fminf(fmaxf(u_raw, 0.0f), 1.0f);
		f32 v     = fminf(fmaxf(v_raw, 0.0f), 1.0f);
		// Planar UVs aligned 1:1 with the ocean GPU shade map (v flipped to match Armory plane UV convention)
		g->tex[i * 2]     = u;
		g->tex[i * 2 + 1] = 1.0f - v;

		f32 dx0 = 0.0f, dy0 = 0.0f, dz0 = 0.0f;
		f32 dlx = 0.0f, dly = 0.0f, dlz = 0.0f;
		f32 drx = 0.0f, dry = 0.0f, drz = 0.0f;
		f32 ddx = 0.0f, ddy = 0.0f, ddz = 0.0f;
		f32 dux = 0.0f, duy = 0.0f, duz = 0.0f;
		f32 xl  = fmaxf(x - ex, min_x);
		f32 xr  = fminf(x + ex, max_x);
		f32 yd  = fmaxf(y - ey, min_y);
		f32 yu  = fminf(y + ey, max_y);
		if (has_disp) {
			ocean_sample_disp3(disp_buf, phys_res, u_raw, v_raw, &dx0, &dy0, &dz0);
			ocean_sample_disp3(disp_buf, phys_res, (xl - min_x) * inv_sx, v_raw, &dlx, &dly, &dlz);
			ocean_sample_disp3(disp_buf, phys_res, (xr - min_x) * inv_sx, v_raw, &drx, &dry, &drz);
			ocean_sample_disp3(disp_buf, phys_res, u_raw, (yd - min_y) * inv_sy, &ddx, &ddy, &ddz);
			ocean_sample_disp3(disp_buf, phys_res, u_raw, (yu - min_y) * inv_sy, &dux, &duy, &duz);
		}
		g->pos[i * 3]     = x + dx0;
		g->pos[i * 3 + 1] = y + dy0;
		g->pos[i * 3 + 2] = z + dz0;

		// Analytical displaced-surface macro normal via central differences
		f32 dx  = fmaxf(xr - xl, 1e-5f);
		f32 dy  = fmaxf(yu - yd, 1e-5f);
		f32 txx = dx + (drx - dlx);
		f32 txy = dry - dly;
		f32 txz = drz - dlz;
		f32 tyx = dux - ddx;
		f32 tyy = dy + (duy - ddy);
		f32 tyz = duz - ddz;
		f32 nx  = txy * tyz - txz * tyy;
		f32 ny  = txz * tyx - txx * tyz;
		f32 nz  = txx * tyy - txy * tyx;
		f32 nl  = sqrtf(nx * nx + ny * ny + nz * nz);
		if (nl > 1e-8f) {
			f32 inv_nl        = (nz < 0.0f ? -1.0f : 1.0f) / nl;
			g->nor[i * 3]     = nx * inv_nl;
			g->nor[i * 3 + 1] = ny * inv_nl;
			g->nor[i * 3 + 2] = nz * inv_nl;
		}
		else {
			g->nor[i * 3]     = 0.0f;
			g->nor[i * 3 + 1] = 0.0f;
			g->nor[i * 3 + 2] = 1.0f;
		}
	}

	nodes_mesh_geo_transform(g, inv);
	return g;
}

void mesh_ocean_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_mesh_modifier, _tr("Ocean"), "MESH_OCEAN", 0xff4982a0, "MESH");
	nodes_mesh_def_mesh(n);
	nodes_mesh_def_value(n, _tr("Resolution"), 256, 64, 256, 1);
	nodes_mesh_def_value(n, _tr("Scale"), 1.0, 0.1, 10.0, 100);
	nodes_mesh_def_value(n, _tr("Wave Height"), 1.0, 0.0, 5.0, 100);
	nodes_mesh_def_value(n, _tr("Wind Speed"), 8.0, 0.5, 30.0, 100);
	nodes_mesh_def_value(n, _tr("Wind Angle"), 20.0, 0.0, 360.0, 10);
	nodes_mesh_def_value(n, _tr("Choppiness"), 1.2, 0.0, 2.5, 100);
	nodes_mesh_def_value(n, _tr("Alignment"), 2.0, 0.5, 8.0, 100);
	nodes_mesh_def_value(n, _tr("Foam"), 2.2, 0.0, 10.0, 100);
	nodes_mesh_def_value(n, _tr("Buoyancy"), 2.0, 0.0, 20.0, 100);
	nodes_mesh_def_value(n, _tr("Seed"), 1, 0, 100, 1);
	any_map_set(nodes_mesh_node_evals, "MESH_OCEAN", mesh_ocean_node_eval);
}
