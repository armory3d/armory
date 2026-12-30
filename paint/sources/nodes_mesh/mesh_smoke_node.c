#include "../global.h"

#define MESH_VOLUME_BLOCK 4 // Cells per side of the blocks rays skip when empty, VOLUME_BLOCK in raytrace_brute

static mesh_volume_t **mesh_volumes      = NULL;
static i32             mesh_volume_count = 0;

mesh_volume_t *mesh_volume_get(i32 uid) {
	for (i32 i = 0; i < mesh_volume_count; ++i) {
		if (mesh_volumes[i]->uid == uid) {
			return mesh_volumes[i];
		}
	}
	return NULL;
}

// Slices side by side, about as wide as tall
void mesh_volume_set(i32 uid, physics_sim_t *grid, u8 *density, u8 *flame, f32 emission) {
	mesh_volume_t *v = mesh_volume_get(uid);
	if (v == NULL) {
		mesh_volumes                      = realloc(mesh_volumes, sizeof(mesh_volume_t *) * (mesh_volume_count + 1));
		v                                 = calloc(1, sizeof(mesh_volume_t));
		v->uid                            = uid;
		mesh_volumes[mesh_volume_count++] = v;
	}
	i32 nx = grid->nx, ny = grid->ny, nz = grid->nz;
	i32 tiles = (i32)ceilf(sqrtf((f32)nz * ny / nx));
	i32 rows  = (nz + tiles - 1) / tiles;
	i32 w = nx * tiles, h = ny * rows;
	if (v->atlas == NULL || v->width != w || v->height != h) {
		free(v->atlas);
		v->atlas = malloc(w * h * 4);
	}
	memset(v->atlas, 0, w * h * 4);
	// Blue marks the blocks of MESH_VOLUME_BLOCK cells without gas, also a cell around them, rays skip those
	i32 n[3] = {nx, ny, nz}, lo[3] = {nx, ny, nz}, hi[3] = {-1, -1, -1};
	i32 bx = (nx + MESH_VOLUME_BLOCK - 1) / MESH_VOLUME_BLOCK, by = (ny + MESH_VOLUME_BLOCK - 1) / MESH_VOLUME_BLOCK;
	i32 bz   = (nz + MESH_VOLUME_BLOCK - 1) / MESH_VOLUME_BLOCK;
	u8 *used = calloc(bx * by * bz, 1);
	for (i32 k = 0; k < nz; ++k) {
		i32 ox = (k % tiles) * nx, oy = (k / tiles) * ny;
		for (i32 j = 0; j < ny; ++j) {
			u8 *row = &v->atlas[((oy + j) * w + ox) * 4];
			for (i32 i = 0; i < nx; ++i) {
				i32 c          = i + nx * (j + ny * k);
				u8  f          = flame != NULL ? flame[c] : 0;
				u8  d          = density != NULL ? density[c] : 0;
				row[i * 4]     = f;
				row[i * 4 + 1] = d;
				if (f == 0 && d == 0) {
					continue;
				}
				// Blocks this cell or its neighbors (2-cell margin for trilinear + sub-voxel warp) fall in
				i32 p[3] = {i, j, k}, b0[3], b1[3];
				for (i32 a = 0; a < 3; ++a) {
					lo[a] = p[a] < lo[a] ? p[a] : lo[a];
					hi[a] = p[a] > hi[a] ? p[a] : hi[a];
					b0[a] = (p[a] > 2 ? p[a] - 2 : 0) / MESH_VOLUME_BLOCK;
					b1[a] = (p[a] + 2 < n[a] ? p[a] + 2 : n[a] - 1) / MESH_VOLUME_BLOCK;
				}
				for (i32 bk = b0[2]; bk <= b1[2]; ++bk) {
					for (i32 bj = b0[1]; bj <= b1[1]; ++bj) {
						for (i32 bi = b0[0]; bi <= b1[0]; ++bi) {
							used[bi + bx * (bj + by * bk)] = 1;
						}
					}
				}
			}
		}
	}
	for (i32 k = 0; k < nz; ++k) {
		i32 ox = (k % tiles) * nx, oy = (k / tiles) * ny;
		for (i32 j = 0; j < ny; ++j) {
			for (i32 i = 0; i < nx; ++i) {
				bool empty                                = !used[i / MESH_VOLUME_BLOCK + bx * (j / MESH_VOLUME_BLOCK + by * (k / MESH_VOLUME_BLOCK))];
				v->atlas[((oy + j) * w + ox + i) * 4 + 2] = empty ? 255 : 0;
			}
		}
	}
	free(used);

	// Two cells of margin so trilinear filtering and sub-voxel warp never clip at the box or empty blocks
	for (i32 a = 0; a < 3; ++a) {
		v->n[a]       = n[a];
		v->box_min[a] = grid->min[a] + (lo[a] > 2 ? lo[a] - 2 : 0) * grid->cell;
		v->box_max[a] = grid->min[a] + (hi[a] + 2 < n[a] ? hi[a] + 3 : n[a]) * grid->cell;
		if (hi[a] < 0) {
			v->box_min[a] = 1.0f;
			v->box_max[a] = -1.0f;
		}
	}
	memcpy(v->min, grid->min, sizeof(f32) * 3);
	v->cell     = grid->cell;
	v->emission = emission;
	v->width    = w;
	v->height   = h;
	v->version++;
}

// Closed surface where the field reaches the level, 0 - 1
mesh_geo_t *mesh_smoke_shell(physics_sim_t *sm, u8 *density, f32 level, i32 smooth) {
	i32 lo[3] = {sm->nx, sm->ny, sm->nz}, hi[3] = {-1, -1, -1};
	for (i32 k = 0; k < sm->nz; ++k) {
		for (i32 j = 0; j < sm->ny; ++j) {
			i32 row = sm->nx * (j + sm->ny * k);
			for (i32 i = 0; i < sm->nx; ++i) {
				if (density[row + i] > 0) {
					if (i < lo[0])
						lo[0] = i;
					if (j < lo[1])
						lo[1] = j;
					if (k < lo[2])
						lo[2] = k;
					if (i > hi[0])
						hi[0] = i;
					if (j > hi[1])
						hi[1] = j;
					if (k > hi[2])
						hi[2] = k;
				}
			}
		}
	}
	if (hi[0] < lo[0]) {
		return ops_geo_create(0, 0);
	}
	i32  sx = hi[0] - lo[0] + 1, sy = hi[1] - lo[1] + 1, sz = hi[2] - lo[2] + 1;
	i32  nx = sx + 2, ny = sy + 2, nz = sz + 2; // Padded to close the surface at the walls
	f32 *f = malloc(sizeof(f32) * nx * ny * nz);
	for (i32 c = 0; c < nx * ny * nz; ++c) {
		f[c] = level;
	}
	for (i32 k = 0; k < sz; ++k) {
		for (i32 j = 0; j < sy; ++j) {
			u8  *src = &density[lo[0] + sm->nx * ((lo[1] + j) + sm->ny * (lo[2] + k))];
			f32 *dst = &f[1 + nx * ((j + 1) + ny * (k + 1))];
			for (i32 i = 0; i < sx; ++i) {
				dst[i] = level - src[i] * (1.0f / 255.0f);
			}
		}
	}
	f32         origin[3] = {sm->min[0] + (lo[0] - 0.5f) * sm->cell, sm->min[1] + (lo[1] - 0.5f) * sm->cell, sm->min[2] + (lo[2] - 0.5f) * sm->cell};
	mesh_geo_t *g         = geom_polygonize_geo(f, nx, ny, nz, origin, sm->cell, smooth);
	free(f);
	return g;
}

bool mesh_volume_skip_surface(mesh_object_t *o) {
	return g_context->viewport_mode == VIEWPORT_MODE_PATH_TRACE && !nodes_mesh_is_referenced_visible(o);
}

// Lightweight proxy box matching the gas bounds, used when path tracing renders the volume directly
mesh_geo_t *mesh_volume_proxy(mesh_volume_t *v) {
	if (v == NULL || v->box_max[0] <= v->box_min[0]) {
		return ops_geo_create(0, 0);
	}
	mesh_geo_t *g       = ops_geo_create(8, 36);
	f32        *mn      = v->box_min;
	f32        *mx      = v->box_max;
	f32         p[8][3] = {
	    {mn[0], mn[1], mn[2]}, {mx[0], mn[1], mn[2]}, {mx[0], mx[1], mn[2]}, {mn[0], mx[1], mn[2]},
	    {mn[0], mn[1], mx[2]}, {mx[0], mn[1], mx[2]}, {mx[0], mx[1], mx[2]}, {mn[0], mx[1], mx[2]},
	};
	static const u32 ind[36] = {
	    0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6, 0, 4, 7, 0, 7, 3, 1, 2, 6, 1, 6, 5,
	};
	for (i32 i = 0; i < 8; ++i) {
		g->pos[i * 3]     = p[i][0];
		g->pos[i * 3 + 1] = p[i][1];
		g->pos[i * 3 + 2] = p[i][2];
		g->nor[i * 3 + 2] = 1.0f;
	}
	memcpy(g->ind, ind, sizeof(ind));
	return g;
}

// Outer surface of the smoke and flame, world space, box projected tex coords
mesh_geo_t *mesh_volume_surface(physics_sim_t *grid, u8 *density, u8 *flame) {
	i32 n   = grid->nx * grid->ny * grid->nz;
	u8 *gas = malloc(n);
	for (i32 c = 0; c < n; ++c) {
		u8 d   = density != NULL ? density[c] : 0;
		u8 f   = flame != NULL ? flame[c] : 0;
		gas[c] = d > f ? d : f;
	}
	mesh_geo_t *g = mesh_smoke_shell(grid, gas, 0.05f, 2);
	free(gas);
	if (g->index_count > 0) {
		f32 dmn[3] = {grid->min[0], grid->min[1], grid->min[2]};
		f32 dmx[3] = {grid->min[0] + grid->nx * grid->cell, grid->min[1] + grid->ny * grid->cell, grid->min[2] + grid->nz * grid->cell};
		ops_geo_uv_box(g, dmn, dmx);
	}
	return g;
}

mesh_geo_t *mesh_smoke_node_eval(ui_node_t *node) {
	mesh_geo_t    *g = nodes_mesh_eval_input(node, 0);
	mesh_object_t *o = nodes_mesh_eval_object;
	if (g->index_count == 0 || o == NULL) {
		return g;
	}
	nodes_mesh_eval_reads_frame = true;

	physics_sim_t *grid;
	u8            *density = sim_world_gas(o->base->uid, node->id, &grid);
	if (density == NULL) {
		return g; // Not simulated yet
	}
	ops_geo_free(g);

	mesh_volume_set(o->base->uid, grid, density, NULL, 0.0f);
	bool skip = mesh_volume_skip_surface(o);
	g         = skip ? mesh_volume_proxy(mesh_volume_get(o->base->uid)) : mesh_volume_surface(grid, density, NULL);
	if (g->index_count == 0) {
		return g;
	}
	nodes_mesh_geo_transform(g, mat4_inv(o->base->transform->world));
	return skip ? g : nodes_mesh_geo_modify(g, node->type, 1.0);
}

void mesh_smoke_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_mesh_modifier, _tr("Smoke"), "MESH_SMOKE", 0xff4982a0, "MESH");
	nodes_mesh_def_mesh(n);
	nodes_mesh_def_value(n, _tr("Resolution"), 32, 8, 128, 1);
	nodes_mesh_def_value(n, _tr("Buoyancy"), 4.0, 0.0, 20.0, 100);
	nodes_mesh_def_value(n, _tr("Vorticity"), 1.0, 0.0, 4.0, 100);
	nodes_mesh_def_value(n, _tr("Dissipation"), 0.2, 0.0, 2.0, 100);
	nodes_mesh_def_value(n, _tr("Emit Frames"), 60, 0, 250, 1);
	nodes_mesh_def_value(n, _tr("Seed"), 1, 0, 100, 1);
	nodes_mesh_def_value(n, _tr("Start Frame"), 0, 0, 10000, 1);
	nodes_mesh_def_value(n, _tr("Velocity"), 0, -50, 50, 100);
	any_map_set(nodes_mesh_node_evals, "MESH_SMOKE", mesh_smoke_node_eval);
}
