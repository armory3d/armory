#include "../global.h"

#define HAIR_MAX_STRANDS      65536
#define HAIR_MAX_GUIDES       2048
#define HAIR_MAX_SEGMENTS     24
#define HAIR_MAX_RENDER_SEGS  96
#define HAIR_MAX_CURL         2.0f
#define HAIR_RADIUS_SCALE     0.01f
#define HAIR_CHILD_GUIDES     3
#define HAIR_MESH_MAX_THREADS 16
#define HAIR_BIND_GRID_RES    16

typedef struct mesh_hair {
	physics_hair_t *sim;
	i32             guide_count;  // Simulated guide strands (<= HAIR_MAX_GUIDES)
	i32             strand_count; // Total rendered strands (guides + interpolated children)
	i32             verts_per_strand;
	i32             input_vc;
	i32             input_ic;
	i32            *tri;          // strand_count: triangle index on input mesh
	f32            *bary;         // strand_count * 3: barycentric weights
	f32            *uv;           // strand_count * 2: scalp UV
	f32            *local_pos;    // strand_count * 3: rest root pos in object space
	f32            *local_nor;    // strand_count * 3: rest root normal in object space
	f32            *local_tan;    // guide_count * 3: rest root tangent in object space
	f32            *guide_phase;  // guide_count: coherent per-lock curl phase [0, 2pi)
	f32            *root_pos;     // guide_count * 3: scratch world root positions
	f32            *root_quat;    // guide_count * 4: scratch world root orientations
	i32            *child_guide;  // (strand_count - guide_count) * 3: bound guide indices (-1 unused)
	f32            *child_weight; // (strand_count - guide_count) * 3: normalized guide weights
	f32            *child_param;  // (strand_count - guide_count) * 3: len_scale, phase, spread_amp
} mesh_hair_t;

static inline u32 hair_rng(u32 *state) {
	u32 x = *state;
	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;
	return x;
}

static inline f32 hair_rand01(u32 *state) {
	return (f32)(hair_rng(state) & 0x00ffffffu) / 16777216.0f;
}

static inline void hair_mat4_pt(const mat4_t *m, const f32 p[3], f32 out[3]) {
	f32 x = p[0], y = p[1], z = p[2];
	out[0] = m->m[0] * x + m->m[4] * y + m->m[8] * z + m->m[12];
	out[1] = m->m[1] * x + m->m[5] * y + m->m[9] * z + m->m[13];
	out[2] = m->m[2] * x + m->m[6] * y + m->m[10] * z + m->m[14];
}

// Build initial orthonormal frame (u, v) perpendicular to tangent t, optionally aligned with ref_dir
static inline void hair_frame_init(const f32 d[3], const f32 *ref_dir, f32 u[3], f32 v[3]) {
	f32 t[3] = {d[0], d[1], d[2]};
	f32 tl   = sqrtf(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
	if (tl > 1e-6f) {
		t[0] /= tl;
		t[1] /= tl;
		t[2] /= tl;
	}
	else {
		t[0] = 0.0f;
		t[1] = 0.0f;
		t[2] = 1.0f;
	}
	f32 ul = 0.0f;
	if (ref_dir != NULL) {
		f32 dt = ref_dir[0] * t[0] + ref_dir[1] * t[1] + ref_dir[2] * t[2];
		u[0]   = ref_dir[0] - t[0] * dt;
		u[1]   = ref_dir[1] - t[1] * dt;
		u[2]   = ref_dir[2] - t[2] * dt;
		ul     = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
	}
	if (ul < 1e-5f) {
		if (fabsf(t[0]) < 0.9f) {
			u[0] = 0.0f;
			u[1] = t[2];
			u[2] = -t[1];
		}
		else {
			u[0] = -t[2];
			u[1] = 0.0f;
			u[2] = t[0];
		}
		ul = fmaxf(sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]), 1e-6f);
	}
	u[0] /= ul;
	u[1] /= ul;
	u[2] /= ul;
	v[0] = t[1] * u[2] - t[2] * u[1];
	v[1] = t[2] * u[0] - t[0] * u[2];
	v[2] = t[0] * u[1] - t[1] * u[0];
}

// Parallel-transport (u, v) onto new tangent direction d
static inline void hair_frame_step(const f32 d[3], f32 u[3], f32 v[3]) {
	f32 dl = sqrtf(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
	if (dl <= 1e-6f) {
		return;
	}
	f32 tx = d[0] / dl, ty = d[1] / dl, tz = d[2] / dl;
	f32 dt = u[0] * tx + u[1] * ty + u[2] * tz;
	u[0] -= tx * dt;
	u[1] -= ty * dt;
	u[2] -= tz * dt;
	f32 ul = sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
	if (ul > 1e-5f) {
		u[0] /= ul;
		u[1] /= ul;
		u[2] /= ul;
	}
	v[0] = ty * u[2] - tz * u[1];
	v[1] = tz * u[0] - tx * u[2];
	v[2] = tx * u[1] - ty * u[0];
}

static mesh_geo_image_t *hair_density_image(ui_node_t *node, i32 socket) {
	ui_node_link_t *link = nodes_mesh_link(nodes_mesh_eval_canvas, node, socket);
	ui_node_t      *from = link != NULL ? ui_get_node(nodes_mesh_eval_canvas->nodes, link->from_id) : NULL;
	if (from != NULL && (string_equals(from->type, "TEX_IMAGE") || string_equals(from->type, "LAYER_MASK"))) {
		return mesh_image_node_get(from, link->from_socket);
	}
	return NULL;
}

// Orthonormal basis [X, Y, Z] (columns) to unit quaternion (x, y, z, w)
static void hair_basis_to_quat(const f32 x[3], const f32 y[3], const f32 z[3], f32 q[4]) {
	f32 m00 = x[0], m01 = y[0], m02 = z[0];
	f32 m10 = x[1], m11 = y[1], m12 = z[1];
	f32 m20 = x[2], m21 = y[2], m22 = z[2];
	f32 tr = m00 + m11 + m22;
	if (tr > 0.0f) {
		f32 s = sqrtf(tr + 1.0f) * 2.0f;
		q[3]  = 0.25f * s;
		q[0]  = (m21 - m12) / s;
		q[1]  = (m02 - m20) / s;
		q[2]  = (m10 - m01) / s;
	}
	else if (m00 > m11 && m00 > m22) {
		f32 s = sqrtf(fmaxf(1.0f + m00 - m11 - m22, 1e-12f)) * 2.0f;
		q[3]  = (m21 - m12) / s;
		q[0]  = 0.25f * s;
		q[1]  = (m01 + m10) / s;
		q[2]  = (m02 + m20) / s;
	}
	else if (m11 > m22) {
		f32 s = sqrtf(fmaxf(1.0f + m11 - m00 - m22, 1e-12f)) * 2.0f;
		q[3]  = (m02 - m20) / s;
		q[0]  = (m01 + m10) / s;
		q[1]  = 0.25f * s;
		q[2]  = (m12 + m21) / s;
	}
	else {
		f32 s = sqrtf(fmaxf(1.0f + m22 - m00 - m11, 1e-12f)) * 2.0f;
		q[3]  = (m10 - m01) / s;
		q[0]  = (m02 + m20) / s;
		q[1]  = (m12 + m21) / s;
		q[2]  = 0.25f * s;
	}
	f32 l = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
	if (l > 1e-6f) {
		q[0] /= l;
		q[1] /= l;
		q[2] /= l;
		q[3] /= l;
	}
	else {
		q[0] = 0.0f;
		q[1] = 0.0f;
		q[2] = 0.0f;
		q[3] = 1.0f;
	}
}

static void hair_compute_world_roots(mesh_hair_t *hr, mesh_object_t *o, mesh_geo_t *local_g) {
	transform_update(o->base->transform);
	mat4_t w       = o->base->transform->world;
	mat4_t nm      = mat4_transpose3(mat4_inv(w));
	bool   use_geo = local_g != NULL && local_g->vertex_count == hr->input_vc && local_g->index_count == hr->input_ic;

	for (i32 s = 0; s < hr->guide_count; s++) {
		f32 lp[3], ln[3], lt[3];
		if (use_geo) {
			i32  t  = hr->tri[s];
			u32  i0 = local_g->ind[t * 3], i1 = local_g->ind[t * 3 + 1], i2 = local_g->ind[t * 3 + 2];
			f32 *b = &hr->bary[s * 3];
			for (i32 k = 0; k < 3; k++) {
				lp[k] = b[0] * local_g->pos[i0 * 3 + k] + b[1] * local_g->pos[i1 * 3 + k] + b[2] * local_g->pos[i2 * 3 + k];
				ln[k] = b[0] * local_g->nor[i0 * 3 + k] + b[1] * local_g->nor[i1 * 3 + k] + b[2] * local_g->nor[i2 * 3 + k];
				lt[k] = local_g->pos[i1 * 3 + k] - local_g->pos[i0 * 3 + k];
			}
		}
		else {
			memcpy(lp, &hr->local_pos[s * 3], sizeof(f32) * 3);
			memcpy(ln, &hr->local_nor[s * 3], sizeof(f32) * 3);
			memcpy(lt, &hr->local_tan[s * 3], sizeof(f32) * 3);
		}

		vec4_t pw = vec4_apply_mat4((vec4_t){lp[0], lp[1], lp[2], 1.0f}, w);
		vec4_t nw = vec4_apply_mat4((vec4_t){ln[0], ln[1], ln[2], 0.0f}, nm);
		vec4_t tw = vec4_apply_mat4((vec4_t){lt[0], lt[1], lt[2], 0.0f}, w);

		f32 z[3] = {nw.x, nw.y, nw.z};
		f32 nl   = sqrtf(z[0] * z[0] + z[1] * z[1] + z[2] * z[2]);
		if (nl > 1e-6f) {
			z[0] /= nl;
			z[1] /= nl;
			z[2] /= nl;
		}
		else {
			z[0] = 0.0f;
			z[1] = 0.0f;
			z[2] = 1.0f;
		}
		f32 t_ref[3] = {tw.x, tw.y, tw.z};
		f32 x[3], y[3];
		hair_frame_init(z, t_ref, x, y);

		hr->root_pos[s * 3 + 0] = pw.x;
		hr->root_pos[s * 3 + 1] = pw.y;
		hr->root_pos[s * 3 + 2] = pw.z;
		hair_basis_to_quat(x, y, z, &hr->root_quat[s * 4]);
	}
}

// Bind each child strand to up to HAIR_CHILD_GUIDES nearest normal-aligned guide strands via a 3D grid
static void hair_bind_children(mesh_hair_t *hr, f32 length, f32 curl, u32 *rng) {
	i32 gc = hr->guide_count;
	i32 cc = hr->strand_count - gc;
	if (cc <= 0 || gc <= 0) {
		return;
	}

	hr->child_guide  = malloc(sizeof(i32) * (size_t)cc * HAIR_CHILD_GUIDES);
	hr->child_weight = malloc(sizeof(f32) * (size_t)cc * HAIR_CHILD_GUIDES);
	hr->child_param  = malloc(sizeof(f32) * (size_t)cc * 3);

	f32 *gnor  = malloc(sizeof(f32) * (size_t)gc * 3);
	f32  mn[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
	f32  mx[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
	for (i32 g = 0; g < gc; g++) {
		const f32 *p = &hr->local_pos[g * 3];
		for (i32 a = 0; a < 3; a++) {
			if (p[a] < mn[a])
				mn[a] = p[a];
			if (p[a] > mx[a])
				mx[a] = p[a];
		}
		const f32 *n = &hr->local_nor[g * 3];
		f32        l = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		if (l > 1e-6f) {
			gnor[g * 3 + 0] = n[0] / l;
			gnor[g * 3 + 1] = n[1] / l;
			gnor[g * 3 + 2] = n[2] / l;
		}
		else {
			gnor[g * 3 + 0] = 0.0f;
			gnor[g * 3 + 1] = 0.0f;
			gnor[g * 3 + 2] = 1.0f;
		}
	}

	const i32 res   = HAIR_BIND_GRID_RES;
	const i32 cells = res * res * res;
	f32       span  = fmaxf(mx[0] - mn[0], fmaxf(mx[1] - mn[1], mx[2] - mn[2]));
	f32       cell  = fmaxf(span / (f32)res, 1e-4f);
	f32       invc  = 1.0f / cell;
	f32       avg_s = fmaxf(span / sqrtf((f32)gc), 1e-4f);
	f32       eps   = (avg_s * 0.25f) * (avg_s * 0.25f) + 1e-10f;

	i32 *head = malloc(sizeof(i32) * (size_t)cells);
	i32 *next = malloc(sizeof(i32) * (size_t)gc);
	for (i32 i = 0; i < cells; i++)
		head[i] = -1;
	for (i32 g = 0; g < gc; g++) {
		const f32 *p  = &hr->local_pos[g * 3];
		i32        gx = (i32)floorf((p[0] - mn[0]) * invc);
		i32        gy = (i32)floorf((p[1] - mn[1]) * invc);
		i32        gz = (i32)floorf((p[2] - mn[2]) * invc);
		gx            = gx < 0 ? 0 : (gx >= res ? res - 1 : gx);
		gy            = gy < 0 ? 0 : (gy >= res ? res - 1 : gy);
		gz            = gz < 0 ? 0 : (gz >= res ? res - 1 : gz);
		i32 ci        = gx + res * (gy + res * gz);
		next[g]       = head[ci];
		head[ci]      = g;
	}

	for (i32 ci = 0; ci < cc; ci++) {
		i32        s     = gc + ci;
		const f32 *cp    = &hr->local_pos[s * 3];
		const f32 *rn    = &hr->local_nor[s * 3];
		f32        rl    = sqrtf(rn[0] * rn[0] + rn[1] * rn[1] + rn[2] * rn[2]);
		f32        cn[3] = {0.0f, 0.0f, 1.0f};
		if (rl > 1e-6f) {
			cn[0] = rn[0] / rl;
			cn[1] = rn[1] / rl;
			cn[2] = rn[2] / rl;
		}
		i32 cx = (i32)floorf((cp[0] - mn[0]) * invc);
		i32 cy = (i32)floorf((cp[1] - mn[1]) * invc);
		i32 cz = (i32)floorf((cp[2] - mn[2]) * invc);
		cx     = cx < 0 ? 0 : (cx >= res ? res - 1 : cx);
		cy     = cy < 0 ? 0 : (cy >= res ? res - 1 : cy);
		cz     = cz < 0 ? 0 : (cz >= res ? res - 1 : cz);

		i32 bg[HAIR_CHILD_GUIDES]  = {-1, -1, -1};
		f32 bd2[HAIR_CHILD_GUIDES] = {FLT_MAX, FLT_MAX, FLT_MAX};
		i32 fb_g                   = 0;
		f32 fb_d2                  = FLT_MAX;

		for (i32 r = 0; r < res; r++) {
			if (bg[HAIR_CHILD_GUIDES - 1] >= 0 && r > 0) {
				f32 min_shell = (f32)(r - 1) * cell;
				if (min_shell * min_shell > bd2[HAIR_CHILD_GUIDES - 1]) {
					break;
				}
			}
			i32 x0 = cx - r < 0 ? 0 : cx - r, x1 = cx + r >= res ? res - 1 : cx + r;
			i32 y0 = cy - r < 0 ? 0 : cy - r, y1 = cy + r >= res ? res - 1 : cy + r;
			i32 z0 = cz - r < 0 ? 0 : cz - r, z1 = cz + r >= res ? res - 1 : cz + r;
			for (i32 z = z0; z <= z1; z++) {
				for (i32 y = y0; y <= y1; y++) {
					for (i32 x = x0; x <= x1; x++) {
						if (r > 0 && abs(x - cx) < r && abs(y - cy) < r && abs(z - cz) < r) {
							continue;
						}
						for (i32 g = head[x + res * (y + res * z)]; g >= 0; g = next[g]) {
							const f32 *gp = &hr->local_pos[g * 3];
							f32        dx = cp[0] - gp[0], dy = cp[1] - gp[1], dz = cp[2] - gp[2];
							f32        d2 = dx * dx + dy * dy + dz * dz;
							if (d2 < fb_d2) {
								fb_d2 = d2;
								fb_g  = g;
							}
							const f32 *gn = &gnor[g * 3];
							if (gn[0] * cn[0] + gn[1] * cn[1] + gn[2] * cn[2] <= 0.35f) {
								continue;
							}
							if (d2 < bd2[HAIR_CHILD_GUIDES - 1]) {
								i32 pos = HAIR_CHILD_GUIDES - 1;
								while (pos > 0 && d2 < bd2[pos - 1]) {
									bd2[pos] = bd2[pos - 1];
									bg[pos]  = bg[pos - 1];
									pos--;
								}
								bd2[pos] = d2;
								bg[pos]  = g;
							}
						}
					}
				}
			}
		}

		if (bg[0] < 0) {
			bg[0]  = fb_g;
			bd2[0] = fb_d2;
		}
		f32 wsum = 0.0f, bw[HAIR_CHILD_GUIDES] = {0.0f, 0.0f, 0.0f};
		for (i32 k = 0; k < HAIR_CHILD_GUIDES; k++) {
			if (bg[k] >= 0) {
				bw[k] = 1.0f / (bd2[k] + eps);
				wsum += bw[k];
			}
		}
		f32 inv_w = wsum > 1e-12f ? 1.0f / wsum : 1.0f;
		for (i32 k = 0; k < HAIR_CHILD_GUIDES; k++) {
			hr->child_guide[ci * HAIR_CHILD_GUIDES + k]  = bg[k];
			hr->child_weight[ci * HAIR_CHILD_GUIDES + k] = bg[k] >= 0 ? bw[k] * inv_w : 0.0f;
		}
		hr->child_param[ci * 3 + 0] = 0.88f + 0.24f * hair_rand01(rng);
		hr->child_param[ci * 3 + 1] = hair_rand01(rng) * 6.2831853f;
		hr->child_param[ci * 3 + 2] = (0.008f + 0.015f * fminf(curl, 1.0f)) * length * (0.4f + 0.6f * hair_rand01(rng));
	}

	free(gnor);
	free(head);
	free(next);
}

mesh_hair_t *mesh_hair_create(mesh_object_t *o, mesh_geo_t *local_g, ui_node_t *node) {
	if (o == NULL || local_g == NULL || local_g->index_count < 3 || local_g->vertex_count < 3) {
		return NULL;
	}

	i32 count    = (i32)math_floor(nodes_mesh_value(node, 1));
	i32 segments = (i32)math_floor(nodes_mesh_value(node, 2));
	f32 length   = fmaxf(nodes_mesh_value(node, 3), 0.01f);
	f32 radius   = fmaxf(nodes_mesh_value(node, 4), 0.0f) * HAIR_RADIUS_SCALE;
	f32 stiff    = fminf(fmaxf(nodes_mesh_value(node, 5), 0.0f), 1.0f);
	f32 damping  = fminf(fmaxf(nodes_mesh_value(node, 6), 0.0f), 1.0f);
	f32 curl     = fminf(fmaxf(nodes_mesh_value(node, 7), 0.0f), HAIR_MAX_CURL);
	f32 volume   = fminf(fmaxf(nodes_mesh_value(node, 8), 0.0f), 1.0f);
	f32 density  = fminf(fmaxf(nodes_mesh_value(node, 9), 0.0f), 1.0f);
	i32 seed     = (i32)math_floor(nodes_mesh_value(node, 10));
	f32 adhesion = node->inputs->length > 11 ? fminf(fmaxf(nodes_mesh_value(node, 11), 0.0f), 1.0f) : 0.5f;

	count                  = count < 1 ? 1 : (count > HAIR_MAX_STRANDS ? HAIR_MAX_STRANDS : count);
	segments               = segments < 2 ? 2 : (segments > HAIR_MAX_SEGMENTS ? HAIR_MAX_SEGMENTS : segments);
	mesh_geo_image_t *mask = hair_density_image(node, 9);
	if (mask == NULL) {
		count = (i32)math_floor((f32)count * density + 0.5f);
		if (count <= 0) {
			return NULL;
		}
	}

	// Area-weighted CDF over input triangles
	i32  nt       = local_g->index_count / 3;
	f32 *cdf      = malloc(sizeof(f32) * (size_t)nt);
	f64  acc_area = 0.0;
	for (i32 t = 0; t < nt; t++) {
		u32  i0 = local_g->ind[t * 3], i1 = local_g->ind[t * 3 + 1], i2 = local_g->ind[t * 3 + 2];
		f32 *a = local_g->pos + i0 * 3, *b = local_g->pos + i1 * 3, *c = local_g->pos + i2 * 3;
		f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
		f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
		f32  cx    = e1[1] * e2[2] - e1[2] * e2[1];
		f32  cy    = e1[2] * e2[0] - e1[0] * e2[2];
		f32  cz    = e1[0] * e2[1] - e1[1] * e2[0];
		acc_area += 0.5 * (f64)sqrtf(cx * cx + cy * cy + cz * cz);
		cdf[t] = (f32)acc_area;
	}
	if (acc_area <= 1e-12) {
		free(cdf);
		return NULL;
	}

	i32 *tri       = malloc(sizeof(i32) * (size_t)count);
	f32 *bary      = malloc(sizeof(f32) * (size_t)count * 3);
	f32 *uv        = malloc(sizeof(f32) * (size_t)count * 2);
	f32 *local_pos = malloc(sizeof(f32) * (size_t)count * 3);
	f32 *local_nor = malloc(sizeof(f32) * (size_t)count * 3);
	i32  max_g     = count < HAIR_MAX_GUIDES ? count : HAIR_MAX_GUIDES;
	f32 *local_tan = malloc(sizeof(f32) * (size_t)max_g * 3);

	u32 rng = (u32)(seed * 747796405u + node->id * 2891336453u + 0x9e3779b9u);
	if (rng == 0)
		rng = 1;
	f32 total_area   = cdf[nt - 1];
	i32 max_attempts = count * (mask != NULL ? 32 : 2);
	i32 placed       = 0;

	for (i32 attempt = 0; attempt < max_attempts && placed < count; attempt++) {
		f32 r  = hair_rand01(&rng) * total_area;
		i32 lo = 0, hi = nt - 1;
		while (lo < hi) {
			i32 mid = (lo + hi) >> 1;
			if (cdf[mid] < r)
				lo = mid + 1;
			else
				hi = mid;
		}
		i32 t  = lo;
		u32 i0 = local_g->ind[t * 3], i1 = local_g->ind[t * 3 + 1], i2 = local_g->ind[t * 3 + 2];
		f32 r1 = sqrtf(hair_rand01(&rng)), r2 = hair_rand01(&rng);
		f32 w0 = 1.0f - r1, w1 = r1 * (1.0f - r2), w2 = r1 * r2;
		f32 tu = w0 * local_g->tex[i0 * 2] + w1 * local_g->tex[i1 * 2] + w2 * local_g->tex[i2 * 2];
		f32 tv = w0 * local_g->tex[i0 * 2 + 1] + w1 * local_g->tex[i1 * 2 + 1] + w2 * local_g->tex[i2 * 2 + 1];
		if (mask != NULL) {
			f32 d = mesh_image_sample(mask, tu, tv).x;
			if (d <= 0.001f || hair_rand01(&rng) > d) {
				continue;
			}
		}

		tri[placed]          = t;
		bary[placed * 3 + 0] = w0;
		bary[placed * 3 + 1] = w1;
		bary[placed * 3 + 2] = w2;
		uv[placed * 2 + 0]   = tu;
		uv[placed * 2 + 1]   = tv;
		for (i32 k = 0; k < 3; k++) {
			local_pos[placed * 3 + k] = w0 * local_g->pos[i0 * 3 + k] + w1 * local_g->pos[i1 * 3 + k] + w2 * local_g->pos[i2 * 3 + k];
			local_nor[placed * 3 + k] = w0 * local_g->nor[i0 * 3 + k] + w1 * local_g->nor[i1 * 3 + k] + w2 * local_g->nor[i2 * 3 + k];
			if (placed < max_g) {
				local_tan[placed * 3 + k] = local_g->pos[i1 * 3 + k] - local_g->pos[i0 * 3 + k];
			}
		}
		placed++;
	}
	free(cdf);

	i32             guide_count = placed < HAIR_MAX_GUIDES ? placed : HAIR_MAX_GUIDES;
	i32             vps         = segments + 1;
	physics_hair_t *sim         = placed > 0 ? physics_hair_create(guide_count, vps) : NULL;
	if (sim == NULL) {
		free(tri);
		free(bary);
		free(uv);
		free(local_pos);
		free(local_nor);
		free(local_tan);
		return NULL;
	}

	mesh_hair_t *hr      = calloc(1, sizeof(mesh_hair_t));
	hr->sim              = sim;
	hr->guide_count      = guide_count;
	hr->strand_count     = placed;
	hr->verts_per_strand = vps;
	hr->input_vc         = local_g->vertex_count;
	hr->input_ic         = local_g->index_count;
	hr->tri              = tri;
	hr->bary             = bary;
	hr->uv               = uv;
	hr->local_pos        = local_pos;
	hr->local_nor        = local_nor;
	hr->local_tan        = local_tan;
	hr->guide_phase      = malloc(sizeof(f32) * (size_t)guide_count);
	hr->root_pos         = malloc(sizeof(f32) * (size_t)guide_count * 3);
	hr->root_quat        = malloc(sizeof(f32) * (size_t)guide_count * 4);

	transform_update(o->base->transform);
	mat4_t mw = o->base->transform->world;
	f32    sx = sqrtf(mw.m[0] * mw.m[0] + mw.m[1] * mw.m[1] + mw.m[2] * mw.m[2]);
	f32    sy = sqrtf(mw.m[4] * mw.m[4] + mw.m[5] * mw.m[5] + mw.m[6] * mw.m[6]);
	f32    sz = sqrtf(mw.m[8] * mw.m[8] + mw.m[9] * mw.m[9] + mw.m[10] * mw.m[10]);
	f32    ws = fmaxf((sx + sy + sz) / 3.0f, 1e-4f);

	sim->stiffness        = stiff;
	sim->damping          = damping;
	sim->friction         = 0.45f;
	sim->thickness        = fmaxf(radius * ws * 1.5f, 0.008f);
	sim->volume           = volume;
	sim->adhesion         = adhesion;
	sim->drag             = 3.0f;
	sim->mass             = fmaxf(0.0005f, 0.25f / (f32)math_max(sim->total_verts, 1));
	sim->scalp_world      = mw;
	sim->scalp_prev_world = mw;
	sim->has_scalp_prev   = 1;
	sim->scalp_inv_world  = mat4_inv(mw);
	sim->ignore_body      = (o->base->_->body != NULL && o->base->_->body->shape == PHYSICS_SHAPE_MESH) ? o->base->_->body->_body : NULL;

	physics_hair_build_scalp_sdf(sim, local_g->pos, local_g->vertex_count, local_g->ind, local_g->index_count);

	// Initialize per-guide rest segment vectors in root-local space (+Z = scalp normal)
	f32 sim_curl = fminf(curl, 1.0f);
	for (i32 s = 0; s < guide_count; s++) {
		f32 len_var            = 0.8f + 0.4f * hair_rand01(&rng);
		f32 seg_len            = (length * ws * len_var) / (f32)segments;
		sim->roots[s * 16 + 3] = seg_len;

		f32 phase          = hair_rand01(&rng) * 6.2831853f;
		hr->guide_phase[s] = phase;
		f32 tilt           = (0.06f + 0.18f * sim_curl) * hair_rand01(&rng);
		f32 turns          = 1.2f + 1.8f * sim_curl;
		f32 amp            = sim_curl * seg_len * 0.35f;

		f32 prev_loc[3] = {0.0f, 0.0f, 0.0f};
		for (i32 j = 1; j < vps; j++) {
			f32 t      = (f32)j / (f32)segments;
			f32 ang    = phase + t * turns * 6.2831853f;
			f32 rad    = amp * t;
			f32 cur[3] = {
			    cosf(phase) * tilt * seg_len * (f32)j + cosf(ang) * rad,
			    sinf(phase) * tilt * seg_len * (f32)j + sinf(ang) * rad,
			    seg_len * (f32)j,
			};
			f32 dx = cur[0] - prev_loc[0], dy = cur[1] - prev_loc[1], dz = cur[2] - prev_loc[2];
			f32 dl                    = fmaxf(sqrtf(dx * dx + dy * dy + dz * dz), 1e-6f);
			i32 vi                    = s * vps + j;
			sim->rest_seg[vi * 3 + 0] = dx / dl * seg_len;
			sim->rest_seg[vi * 3 + 1] = dy / dl * seg_len;
			sim->rest_seg[vi * 3 + 2] = dz / dl * seg_len;
			prev_loc[0] += sim->rest_seg[vi * 3 + 0];
			prev_loc[1] += sim->rest_seg[vi * 3 + 1];
			prev_loc[2] += sim->rest_seg[vi * 3 + 2];
		}
	}

	hair_bind_children(hr, length, curl, &rng);

	f32 frame_dt = 1.0f / (f32)math_max(1, tab_timeline_get_frame_rate());
	hair_compute_world_roots(hr, o, local_g);
	physics_hair_set_roots(sim, hr->root_pos, hr->root_quat, frame_dt, 1);
	bool rest_pose = node->buttons != NULL && node->buttons->length > 2 ? nodes_mesh_button(node, 2) > 0 : true;
	if (rest_pose) {
		physics_hair_settle(sim, frame_dt, 96);
	}
	return hr;
}

void mesh_hair_destroy(mesh_hair_t *hr) {
	if (hr == NULL) {
		return;
	}
	physics_hair_destroy(hr->sim);
	free(hr->tri);
	free(hr->bary);
	free(hr->uv);
	free(hr->local_pos);
	free(hr->local_nor);
	free(hr->local_tan);
	free(hr->guide_phase);
	free(hr->root_pos);
	free(hr->root_quat);
	free(hr->child_guide);
	free(hr->child_weight);
	free(hr->child_param);
	free(hr);
}

void mesh_hair_frame(mesh_hair_t *hr, mesh_object_t *o, mesh_geo_t *local_g, f32 dt, physics_sim_t *grid) {
	if (hr == NULL || hr->sim == NULL || o == NULL) {
		return;
	}
	hair_compute_world_roots(hr, o, local_g);
	hr->sim->scalp_prev_world = hr->sim->has_scalp_prev ? hr->sim->scalp_world : o->base->transform->world;
	hr->sim->scalp_world      = o->base->transform->world;
	hr->sim->has_scalp_prev   = 1;
	hr->sim->scalp_inv_world  = mat4_inv(o->base->transform->world);
	hr->sim->ignore_body      = (o->base->_->body != NULL && o->base->_->body->shape == PHYSICS_SHAPE_MESH) ? o->base->_->body->_body : NULL;
	physics_hair_set_roots(hr->sim, hr->root_pos, hr->root_quat, dt, 0);
	physics_hair_step(hr->sim, dt, grid);
}

// Export strand sample points (pos3, vel3) as fluid/smoke obstacles
i32 mesh_hair_obstacles(mesh_hair_t *hr, f32 *out, i32 stride_verts) {
	if (hr == NULL || hr->sim == NULL) {
		return 0;
	}
	physics_hair_t *sim  = hr->sim;
	i32             step = stride_verts > 1 ? stride_verts : 1;
	if (sim->verts_per_strand > 1 && (step % sim->verts_per_strand) == 0) {
		step++;
	}
	i32 count = 0;
	for (i32 i = 0; i < sim->total_verts; i += step) {
		if (i % sim->verts_per_strand == 0) {
			continue; // Skip pinned roots
		}
		f32 *dst = out + count * 6;
		memcpy(dst, &sim->pos[i * 3], sizeof(f32) * 3);
		memcpy(dst + 3, &sim->vel[i * 3], sizeof(f32) * 3);
		count++;
	}
	return count;
}

typedef struct {
	const mesh_hair_t *hr;
	const mesh_geo_t  *in;
	const f32         *guide_lpts;
	mesh_geo_t        *g;
	mat4_t             mw;
	mat4_t             inv;
	i32                base_vc;
	i32                base_ic;
	i32                strand_vc;
	i32                strand_ic;
	i32                rsegs;
	i32                shape;
	f32                radius;
	f32                curl;
	f32                local_min_d;
	f32                world_min_d;
	f32                child_dca;
	f32                child_dsa;
	bool               flip;
	bool               use_in_roots;
	bool               use_sdf_push;
	bool               use_world_sdf;
	i32                start;
	i32                end;
} hair_mesh_job_t;

static bool hair_push_sdf_local(const hair_mesh_job_t *job, f32 p[3], f32 local_min_d, f32 world_min_d) {
	bool pushed = false;
	if (job->use_sdf_push) {
		f32 sd[4];
		if (physics_hair_sample_scalp_sdf(job->hr->sim, p, local_min_d, sd)) {
			f32 nll = sqrtf(sd[1] * sd[1] + sd[2] * sd[2] + sd[3] * sd[3]);
			if (nll > 1e-6f) {
				f32 pen = (local_min_d - sd[0]) / nll;
				p[0] += sd[1] * pen;
				p[1] += sd[2] * pen;
				p[2] += sd[3] * pen;
				pushed = true;
			}
		}
	}
	if (job->use_world_sdf) {
		f32 pw[3], sd[4];
		hair_mat4_pt(&job->mw, p, pw);
		if (physics_hair_sample_world_sdf(job->hr->sim, pw, world_min_d, sd)) {
			f32 nll = sqrtf(sd[1] * sd[1] + sd[2] * sd[2] + sd[3] * sd[3]);
			if (nll > 1e-6f) {
				f32 pen = (world_min_d - sd[0]) / nll;
				pw[0] += sd[1] * pen;
				pw[1] += sd[2] * pen;
				pw[2] += sd[3] * pen;
				hair_mat4_pt(&job->inv, pw, p);
				pushed = true;
			}
		}
	}
	return pushed;
}

static bool hair_push_sdf_mid_local(const hair_mesh_job_t *job, const f32 pa[3], f32 pb[3], f32 local_min_d, f32 world_min_d) {
	f32 pm[3]  = {(pa[0] + pb[0]) * 0.5f, (pa[1] + pb[1]) * 0.5f, (pa[2] + pb[2]) * 0.5f};
	f32 org[3] = {pm[0], pm[1], pm[2]};
	if (!hair_push_sdf_local(job, pm, local_min_d, world_min_d)) {
		return false;
	}
	pb[0] += pm[0] - org[0];
	pb[1] += pm[1] - org[1];
	pb[2] += pm[2] - org[2];
	return true;
}

static void hair_build_child_strand(const hair_mesh_job_t *job, i32 s, f32 *lpts) {
	const mesh_hair_t *hr   = job->hr;
	const i32          vps  = hr->verts_per_strand;
	const i32          segs = vps - 1;
	const i32          ci   = s - hr->guide_count;

	if (job->use_in_roots) {
		i32        t  = hr->tri[s];
		u32        i0 = job->in->ind[t * 3], i1 = job->in->ind[t * 3 + 1], i2 = job->in->ind[t * 3 + 2];
		const f32 *b = &hr->bary[s * 3];
		for (i32 k = 0; k < 3; k++) {
			lpts[k] = b[0] * job->in->pos[i0 * 3 + k] + b[1] * job->in->pos[i1 * 3 + k] + b[2] * job->in->pos[i2 * 3 + k];
		}
	}
	else {
		memcpy(lpts, &hr->local_pos[s * 3], sizeof(f32) * 3);
	}

	const i32 *bg = &hr->child_guide[ci * HAIR_CHILD_GUIDES];
	f32        bw[HAIR_CHILD_GUIDES];
	for (i32 k = 0; k < HAIR_CHILD_GUIDES; k++)
		bw[k] = hr->child_weight[ci * HAIR_CHILD_GUIDES + k];

	// Suppress secondary guides that diverged across an obstacle (e.g. split around an ear or part)
	const f32 *p0    = &job->guide_lpts[bg[0] * vps * 3];
	f32        d0[3] = {p0[segs * 3 + 0] - p0[0], p0[segs * 3 + 1] - p0[1], p0[segs * 3 + 2] - p0[2]};
	f32        s0[3] = {p0[3] - p0[0], p0[4] - p0[1], p0[5] - p0[2]};
	f32        s0l   = sqrtf(s0[0] * s0[0] + s0[1] * s0[1] + s0[2] * s0[2]);
	f32        wsum  = bw[0];
	for (i32 k = 1; k < HAIR_CHILD_GUIDES; k++) {
		if (bg[k] < 0 || bw[k] <= 0.0f) {
			bw[k] = 0.0f;
			continue;
		}
		const f32 *pk  = &job->guide_lpts[bg[k] * vps * 3];
		f32        rkx = pk[0] - p0[0], rky = pk[1] - p0[1], rkz = pk[2] - p0[2];
		f32        rd  = sqrtf(rkx * rkx + rky * rky + rkz * rkz);
		f32        dkx = (pk[segs * 3 + 0] - pk[0]) - d0[0];
		f32        dky = (pk[segs * 3 + 1] - pk[1]) - d0[1];
		f32        dkz = (pk[segs * 3 + 2] - pk[2]) - d0[2];
		f32        td2 = dkx * dkx + dky * dky + dkz * dkz;
		f32        msp = fmaxf(rd * 2.5f, s0l * 2.5f);
		bw[k] /= (1.0f + td2 / (msp * msp + 1e-8f));
		wsum += bw[k];
	}
	f32 inv_w = wsum > 1e-12f ? 1.0f / wsum : 1.0f;
	for (i32 k = 0; k < HAIR_CHILD_GUIDES; k++)
		bw[k] *= inv_w;

	f32 len_scale  = hr->child_param[ci * 3 + 0];
	f32 phase      = hr->child_param[ci * 3 + 1];
	f32 spread_amp = hr->child_param[ci * 3 + 2];
	f32 seg_lens[HAIR_MAX_SEGMENTS + 1];

	// Incremental trig rotation for ang = phase + (j / segs) * pi
	f32 ca = cosf(phase), sa = sinf(phase);
	f32 dca = job->child_dca, dsa = job->child_dsa;
	f32 inv_segs    = 1.0f / (f32)segs;
	f32 prev_off[3] = {0.0f, 0.0f, 0.0f};
	for (i32 j = 1; j < vps; j++) {
		f32 nca = ca * dca - sa * dsa;
		sa      = sa * dca + ca * dsa;
		ca      = nca;

		f32 sx = 0.0f, sy = 0.0f, sz = 0.0f, blen = 0.0f;
		for (i32 k = 0; k < HAIR_CHILD_GUIDES; k++) {
			if (bg[k] < 0 || bw[k] <= 0.0f)
				continue;
			const f32 *pk = &job->guide_lpts[bg[k] * vps * 3];
			f32        dx = pk[j * 3 + 0] - pk[(j - 1) * 3 + 0];
			f32        dy = pk[j * 3 + 1] - pk[(j - 1) * 3 + 1];
			f32        dz = pk[j * 3 + 2] - pk[(j - 1) * 3 + 2];
			sx += dx * bw[k];
			sy += dy * bw[k];
			sz += dz * bw[k];
			blen += sqrtf(dx * dx + dy * dy + dz * dz) * bw[k];
		}
		f32 target  = blen * len_scale;
		seg_lens[j] = target;
		f32 sl      = sqrtf(sx * sx + sy * sy + sz * sz);
		if (sl > 1e-6f) {
			f32 sc = target / sl;
			sx *= sc;
			sy *= sc;
			sz *= sc;
		}
		f32 t   = (f32)j * inv_segs;
		f32 env = t * sqrtf(t) * spread_amp;
		f32 ax  = fabsf(sx) < 0.8f * target ? 1.0f : 0.0f;
		f32 ay  = 1.0f - ax;
		f32 ux = -sz * ay, uy = sz * ax, uz = sx * ay - sy * ax;
		f32 ul         = sqrtf(ux * ux + uy * uy + uz * uz);
		f32 cur_off[3] = {0.0f, 0.0f, 0.0f};
		if (ul > 1e-6f && target > 1e-6f) {
			ux /= ul;
			uy /= ul;
			uz /= ul;
			f32 inv_t = 1.0f / target;
			f32 tx = sx * inv_t, ty = sy * inv_t, tz = sz * inv_t;
			f32 vx = ty * uz - tz * uy, vy = tz * ux - tx * uz, vz = tx * uy - ty * ux;
			f32 ce = ca * env, se = sa * env;
			cur_off[0] = ux * ce + vx * se;
			cur_off[1] = uy * ce + vy * se;
			cur_off[2] = uz * ce + vz * se;
		}
		lpts[j * 3 + 0] = lpts[(j - 1) * 3 + 0] + sx + (cur_off[0] - prev_off[0]);
		lpts[j * 3 + 1] = lpts[(j - 1) * 3 + 1] + sy + (cur_off[1] - prev_off[1]);
		lpts[j * 3 + 2] = lpts[(j - 1) * 3 + 2] + sz + (cur_off[2] - prev_off[2]);
		prev_off[0]     = cur_off[0];
		prev_off[1]     = cur_off[1];
		prev_off[2]     = cur_off[2];
	}

	if (job->use_sdf_push || job->use_world_sdf) {
		for (i32 j = 1; j < vps; j++) {
			f32 *pa = &lpts[(j - 1) * 3];
			f32 *pb = &lpts[j * 3];
			f32  dx = pb[0] - pa[0], dy = pb[1] - pa[1], dz = pb[2] - pa[2];
			f32  dl = sqrtf(dx * dx + dy * dy + dz * dz);
			if (dl > 1e-6f && seg_lens[j] > 1e-6f) {
				f32 sc = seg_lens[j] / dl;
				pb[0]  = pa[0] + dx * sc;
				pb[1]  = pa[1] + dy * sc;
				pb[2]  = pa[2] + dz * sc;
			}
			f32 lmin = j == 1 ? job->local_min_d * 0.35f : job->local_min_d;
			f32 wmin = j == 1 ? job->world_min_d * 0.35f : job->world_min_d;
			hair_push_sdf_local(job, pb, lmin, wmin);
			if (j >= 2) {
				hair_push_sdf_mid_local(job, pa, pb, job->local_min_d, job->world_min_d);
			}
		}
	}
}

// Resample simulated spine via Catmull-Rom (when rsegs > segs) and apply coherent 3D helical curl
static void hair_apply_curl(const hair_mesh_job_t *job, i32 s, const f32 *spine, f32 *out) {
	const mesh_hair_t *hr    = job->hr;
	const i32          segs  = hr->verts_per_strand - 1;
	const i32          rsegs = job->rsegs;
	const f32          curl  = job->curl;

	f32        smooth_buf[(HAIR_MAX_RENDER_SEGS + 1) * 3];
	const f32 *smooth = spine;
	if (rsegs != segs) {
		f32 *dst = curl <= 0.02f ? out : smooth_buf;
		memcpy(&dst[0], &spine[0], sizeof(f32) * 3);
		memcpy(&dst[rsegs * 3], &spine[segs * 3], sizeof(f32) * 3);
		f32 scale = (f32)segs / (f32)rsegs;
		for (i32 j = 1; j < rsegs; j++) {
			f32 u  = (f32)j * scale;
			i32 si = (i32)u;
			if (si >= segs)
				si = segs - 1;
			f32        f = u - (f32)si, f2 = f * f, f3 = f2 * f;
			i32        i0 = si > 0 ? si - 1 : 0, i3 = si + 2 <= segs ? si + 2 : segs;
			const f32 *p0 = &spine[i0 * 3], *p1 = &spine[si * 3], *p2 = &spine[(si + 1) * 3], *p3 = &spine[i3 * 3];
			for (i32 k = 0; k < 3; k++) {
				dst[j * 3 + k] = 0.5f * ((2.0f * p1[k]) + (-p0[k] + p2[k]) * f + (2.0f * p0[k] - 5.0f * p1[k] + 4.0f * p2[k] - p3[k]) * f2 +
				                         (-p0[k] + 3.0f * p1[k] - 3.0f * p2[k] + p3[k]) * f3);
			}
		}
		if (curl <= 0.02f) {
			return;
		}
		smooth = smooth_buf;
	}

	f32 total_len = 0.0f;
	for (i32 j = 1; j <= rsegs; j++) {
		f32 dx = smooth[j * 3 + 0] - smooth[(j - 1) * 3 + 0];
		f32 dy = smooth[j * 3 + 1] - smooth[(j - 1) * 3 + 1];
		f32 dz = smooth[j * 3 + 2] - smooth[(j - 1) * 3 + 2];
		total_len += sqrtf(dx * dx + dy * dy + dz * dz);
	}
	if (total_len < 1e-5f) {
		memcpy(out, smooth, sizeof(f32) * (size_t)(rsegs + 1) * 3);
		return;
	}

	u32 rng   = (u32)(s + 1) * 747796405u + 2891336453u;
	f32 r_amp = hair_rand01(&rng);
	f32 r_frq = hair_rand01(&rng);
	f32 r_jit = hair_rand01(&rng);
	i32 g0    = s < hr->guide_count ? s : hr->child_guide[(s - hr->guide_count) * HAIR_CHILD_GUIDES];
	if (g0 < 0 || g0 >= hr->guide_count)
		g0 = 0;
	f32 phase    = hr->guide_phase[g0] + (s < hr->guide_count ? 0.0f : (r_jit - 0.5f) * 0.9f);
	f32 turns    = (1.5f + 5.5f * curl) * (0.90f + 0.20f * r_frq);
	f32 base_amp = total_len * (0.065f * curl / (1.0f + 0.85f * curl * curl)) * (0.80f + 0.40f * r_amp);

	f32 t0[3] = {smooth[3] - smooth[0], smooth[4] - smooth[1], smooth[5] - smooth[2]};
	f32 uvec[3], vvec[3];
	hair_frame_init(t0, &hr->local_tan[g0 * 3], uvec, vvec);

	// Incremental trig rotation for ang = phase + (j / rsegs) * turns * 2pi
	f32 inv_rsegs = 1.0f / (f32)rsegs;
	f32 d_ang     = turns * 6.2831853f * inv_rsegs;
	f32 ca = cosf(phase), sa = sinf(phase);
	f32 dca = cosf(d_ang), dsa = sinf(d_ang);

	memcpy(&out[0], &smooth[0], sizeof(f32) * 3);
	for (i32 j = 1; j <= rsegs; j++) {
		f32 nca = ca * dca - sa * dsa;
		sa      = sa * dca + ca * dsa;
		ca      = nca;

		f32 tang[3];
		if (j < rsegs) {
			tang[0] = smooth[(j + 1) * 3 + 0] - smooth[(j - 1) * 3 + 0];
			tang[1] = smooth[(j + 1) * 3 + 1] - smooth[(j - 1) * 3 + 1];
			tang[2] = smooth[(j + 1) * 3 + 2] - smooth[(j - 1) * 3 + 2];
		}
		else {
			tang[0] = smooth[j * 3 + 0] - smooth[(j - 1) * 3 + 0];
			tang[1] = smooth[j * 3 + 1] - smooth[(j - 1) * 3 + 1];
			tang[2] = smooth[j * 3 + 2] - smooth[(j - 1) * 3 + 2];
		}
		hair_frame_step(tang, uvec, vvec);

		f32 t     = (f32)j * inv_rsegs;
		f32 ein   = (t - 0.05f) * (1.0f / 0.30f);
		ein       = ein < 0.0f ? 0.0f : (ein > 1.0f ? 1.0f : ein);
		ein       = ein * ein * (3.0f - 2.0f * ein);
		f32 amp_j = base_amp * ein * (1.0f - 0.12f * t * t);
		f32 ce = ca * amp_j, se = sa * amp_j;
		f32 off[3] = {uvec[0] * ce + vvec[0] * se, uvec[1] * ce + vvec[1] * se, uvec[2] * ce + vvec[2] * se};
		f32 lmin   = t < 0.12f ? job->local_min_d * 0.4f : job->local_min_d;
		f32 wmin   = t < 0.12f ? job->world_min_d * 0.4f : job->world_min_d;

		// Attenuate and clamp inward curl component against un-curled spine clearance (prevents crossing thin ears)
		if (job->use_sdf_push) {
			f32 sd_s[4];
			if (physics_hair_sample_scalp_sdf(hr->sim, &smooth[j * 3], lmin + 0.030f, sd_s)) {
				f32 clearance = sd_s[0] - lmin;
				f32 prox      = clearance * (1.0f / 0.030f);
				prox          = prox < 0.0f ? 0.0f : (prox > 1.0f ? 1.0f : prox);
				f32 damp      = 0.25f + 0.75f * prox;
				off[0] *= damp;
				off[1] *= damp;
				off[2] *= damp;
				f32 nll = sqrtf(sd_s[1] * sd_s[1] + sd_s[2] * sd_s[2] + sd_s[3] * sd_s[3]);
				if (nll > 1e-6f) {
					f32 nx = sd_s[1] / nll, ny = sd_s[2] / nll, nz = sd_s[3] / nll;
					f32 dn    = off[0] * nx + off[1] * ny + off[2] * nz;
					f32 avail = clearance > 0.0f ? clearance * 0.5f : 0.0f;
					if (dn < -avail) {
						f32 fix = -avail - dn;
						off[0] += nx * fix;
						off[1] += ny * fix;
						off[2] += nz * fix;
					}
				}
			}
		}
		if (job->use_world_sdf) {
			f32 pw[3], sd_w[4];
			hair_mat4_pt(&job->mw, &smooth[j * 3], pw);
			if (physics_hair_sample_world_sdf(hr->sim, pw, wmin + 0.045f, sd_w)) {
				f32 clearance = sd_w[0] - wmin;
				f32 prox      = clearance * (1.0f / 0.045f);
				prox          = prox < 0.0f ? 0.0f : (prox > 1.0f ? 1.0f : prox);
				f32 damp      = 0.35f + 0.65f * prox;
				off[0] *= damp;
				off[1] *= damp;
				off[2] *= damp;
				f32 nll = sqrtf(sd_w[1] * sd_w[1] + sd_w[2] * sd_w[2] + sd_w[3] * sd_w[3]);
				if (nll > 1e-6f) {
					f32 cur_l[3] = {smooth[j * 3 + 0] + off[0], smooth[j * 3 + 1] + off[1], smooth[j * 3 + 2] + off[2]};
					f32 wo[3];
					hair_mat4_pt(&job->mw, cur_l, wo);
					f32 nx = sd_w[1] / nll, ny = sd_w[2] / nll, nz = sd_w[3] / nll;
					f32 dn    = (wo[0] - pw[0]) * nx + (wo[1] - pw[1]) * ny + (wo[2] - pw[2]) * nz;
					f32 avail = clearance > 0.0f ? clearance * 0.5f : 0.0f;
					if (dn < -avail) {
						f32 fix = -avail - dn;
						wo[0] += nx * fix;
						wo[1] += ny * fix;
						wo[2] += nz * fix;
						f32 lo[3];
						hair_mat4_pt(&job->inv, wo, lo);
						off[0] = lo[0] - smooth[j * 3 + 0];
						off[1] = lo[1] - smooth[j * 3 + 1];
						off[2] = lo[2] - smooth[j * 3 + 2];
					}
				}
			}
		}

		out[j * 3 + 0] = smooth[j * 3 + 0] + off[0];
		out[j * 3 + 1] = smooth[j * 3 + 1] + off[1];
		out[j * 3 + 2] = smooth[j * 3 + 2] + off[2];

		if (job->use_sdf_push || job->use_world_sdf) {
			hair_push_sdf_local(job, &out[j * 3], lmin, wmin);
			if (j >= 2 && hair_push_sdf_mid_local(job, &out[(j - 1) * 3], &out[j * 3], lmin, wmin)) {
				hair_push_sdf_local(job, &out[j * 3], lmin, wmin);
			}
		}
	}
}

static void hair_mesh_worker(void *param) {
	hair_mesh_job_t   *job       = (hair_mesh_job_t *)param;
	const mesh_hair_t *hr        = job->hr;
	mesh_geo_t        *g         = job->g;
	const i32          vps       = hr->verts_per_strand;
	const i32          segs      = job->rsegs;
	const i32          rvps      = segs + 1;
	const i32          shape     = job->shape;
	const f32          radius    = job->radius;
	const bool         flip      = job->flip;
	const i32          base_vc   = job->base_vc;
	const i32          base_ic   = job->base_ic;
	const i32          strand_vc = job->strand_vc;
	const i32          strand_ic = job->strand_ic;
	const bool         need_curl = job->rsegs != vps - 1 || job->curl > 0.02f;
	const f32          inv_segs  = 1.0f / (f32)segs;

	// 3-sided prism unit circle offsets (0, 120, 240 deg)
	const f32 c3[3] = {1.0f, -0.5f, -0.5f};
	const f32 s3[3] = {0.0f, 0.8660254f, -0.8660254f};

	f32 spine_buf[(HAIR_MAX_SEGMENTS + 1) * 3];
	f32 lpts_buf[(HAIR_MAX_RENDER_SEGS + 1) * 3];

	for (i32 s = job->start; s < job->end; s++) {
		const f32 *spine;
		if (s < hr->guide_count) {
			spine = &job->guide_lpts[s * vps * 3];
		}
		else {
			hair_build_child_strand(job, s, spine_buf);
			spine = spine_buf;
		}
		const f32 *lpts = spine;
		if (need_curl) {
			hair_apply_curl(job, s, spine, lpts_buf);
			lpts = lpts_buf;
		}

		f32 t0[3] = {lpts[3] - lpts[0], lpts[4] - lpts[1], lpts[5] - lpts[2]};
		f32 uvec[3], vvec[3];
		hair_frame_init(t0, NULL, uvec, vvec);

		f32 tu = hr->uv[s * 2 + 0];
		f32 tv = hr->uv[s * 2 + 1];
		i32 vb = base_vc + s * strand_vc;
		i32 ib = base_ic + s * strand_ic;

		if (shape == 0) {
			for (i32 j = 0; j < segs; j++) {
				if (j > 0) {
					f32 tang[3] = {lpts[(j + 1) * 3] - lpts[(j - 1) * 3], lpts[(j + 1) * 3 + 1] - lpts[(j - 1) * 3 + 1],
					               lpts[(j + 1) * 3 + 2] - lpts[(j - 1) * 3 + 2]};
					hair_frame_step(tang, uvec, vvec);
				}
				f32        rj = radius * (1.0f - (f32)j * inv_segs * 0.85f);
				const f32 *cp = &lpts[j * 3];
				for (i32 k = 0; k < 3; k++) {
					i32 vi             = vb + j * 3 + k;
					f32 nx             = uvec[0] * c3[k] + vvec[0] * s3[k];
					f32 ny             = uvec[1] * c3[k] + vvec[1] * s3[k];
					f32 nz             = uvec[2] * c3[k] + vvec[2] * s3[k];
					g->pos[vi * 3 + 0] = cp[0] + nx * rj;
					g->pos[vi * 3 + 1] = cp[1] + ny * rj;
					g->pos[vi * 3 + 2] = cp[2] + nz * rj;
					g->nor[vi * 3 + 0] = nx;
					g->nor[vi * 3 + 1] = ny;
					g->nor[vi * 3 + 2] = nz;
					g->tex[vi * 2 + 0] = tu;
					g->tex[vi * 2 + 1] = tv;
				}
			}
			i32 tip = vb + segs * 3;
			memcpy(&g->pos[tip * 3], &lpts[segs * 3], sizeof(f32) * 3);
			f32 tip_n[3]        = {lpts[segs * 3] - lpts[(segs - 1) * 3], lpts[segs * 3 + 1] - lpts[(segs - 1) * 3 + 1],
			                       lpts[segs * 3 + 2] - lpts[(segs - 1) * 3 + 2]};
			f32 tnl             = fmaxf(sqrtf(tip_n[0] * tip_n[0] + tip_n[1] * tip_n[1] + tip_n[2] * tip_n[2]), 1e-6f);
			g->nor[tip * 3 + 0] = tip_n[0] / tnl;
			g->nor[tip * 3 + 1] = tip_n[1] / tnl;
			g->nor[tip * 3 + 2] = tip_n[2] / tnl;
			g->tex[tip * 2 + 0] = tu;
			g->tex[tip * 2 + 1] = tv;

			u32 *ind = &g->ind[ib];
			if (!flip) {
				for (i32 j = 0; j < segs - 1; j++) {
					u32 r0 = (u32)(vb + j * 3), r1 = r0 + 3;
					for (i32 k = 0; k < 3; k++) {
						u32 kn = (u32)(k == 2 ? 0 : k + 1);
						u32 a = r0 + (u32)k, b = r0 + kn, c = r1 + (u32)k, d = r1 + kn;
						*ind++ = a;
						*ind++ = b;
						*ind++ = c;
						*ind++ = b;
						*ind++ = d;
						*ind++ = c;
					}
				}
				u32 rl = (u32)(vb + (segs - 1) * 3);
				for (i32 k = 0; k < 3; k++) {
					u32 kn = (u32)(k == 2 ? 0 : k + 1);
					*ind++ = rl + (u32)k;
					*ind++ = rl + kn;
					*ind++ = (u32)tip;
				}
			}
			else {
				for (i32 j = 0; j < segs - 1; j++) {
					u32 r0 = (u32)(vb + j * 3), r1 = r0 + 3;
					for (i32 k = 0; k < 3; k++) {
						u32 kn = (u32)(k == 2 ? 0 : k + 1);
						u32 a = r0 + (u32)k, b = r0 + kn, c = r1 + (u32)k, d = r1 + kn;
						*ind++ = a;
						*ind++ = c;
						*ind++ = b;
						*ind++ = b;
						*ind++ = c;
						*ind++ = d;
					}
				}
				u32 rl = (u32)(vb + (segs - 1) * 3);
				for (i32 k = 0; k < 3; k++) {
					u32 kn = (u32)(k == 2 ? 0 : k + 1);
					*ind++ = rl + (u32)k;
					*ind++ = (u32)tip;
					*ind++ = rl + kn;
				}
			}
		}
		else {
			for (i32 j = 0; j < rvps; j++) {
				if (j > 0) {
					f32 tang[3];
					if (j == segs) {
						tang[0] = lpts[j * 3] - lpts[(j - 1) * 3];
						tang[1] = lpts[j * 3 + 1] - lpts[(j - 1) * 3 + 1];
						tang[2] = lpts[j * 3 + 2] - lpts[(j - 1) * 3 + 2];
					}
					else {
						tang[0] = lpts[(j + 1) * 3] - lpts[(j - 1) * 3];
						tang[1] = lpts[(j + 1) * 3 + 1] - lpts[(j - 1) * 3 + 1];
						tang[2] = lpts[(j + 1) * 3 + 2] - lpts[(j - 1) * 3 + 2];
					}
					hair_frame_step(tang, uvec, vvec);
				}
				f32        hw = radius * 1.5f * (1.0f - (f32)j * inv_segs);
				const f32 *cp = &lpts[j * 3];
				i32        v0 = vb + j * 2, v1 = v0 + 1;
				g->pos[v0 * 3 + 0] = cp[0] - uvec[0] * hw;
				g->pos[v0 * 3 + 1] = cp[1] - uvec[1] * hw;
				g->pos[v0 * 3 + 2] = cp[2] - uvec[2] * hw;
				g->pos[v1 * 3 + 0] = cp[0] + uvec[0] * hw;
				g->pos[v1 * 3 + 1] = cp[1] + uvec[1] * hw;
				g->pos[v1 * 3 + 2] = cp[2] + uvec[2] * hw;
				memcpy(&g->nor[v0 * 3], vvec, sizeof(f32) * 3);
				memcpy(&g->nor[v1 * 3], vvec, sizeof(f32) * 3);
				g->tex[v0 * 2 + 0] = tu;
				g->tex[v0 * 2 + 1] = tv;
				g->tex[v1 * 2 + 0] = tu;
				g->tex[v1 * 2 + 1] = tv;
			}
			u32 *ind = &g->ind[ib];
			for (i32 j = 0; j < segs; j++) {
				u32 a = (u32)(vb + j * 2), b = a + 1, c = a + 2, d = a + 3;
				*ind++ = a;
				*ind++ = flip ? c : b;
				*ind++ = flip ? b : c;
				*ind++ = b;
				*ind++ = flip ? c : d;
				*ind++ = flip ? d : c;
			}
		}
	}
}

mesh_geo_t *mesh_hair_node_eval(ui_node_t *node) {
	mesh_geo_t    *in = nodes_mesh_eval_input(node, 0);
	mesh_object_t *o  = nodes_mesh_eval_object;
	if (in->index_count == 0 || o == NULL) {
		return in;
	}
	nodes_mesh_eval_reads_frame = true;

	f32         *world_pos = NULL;
	mesh_hair_t *hr        = sim_world_hair(o->base->uid, node->id, &world_pos);
	if (hr == NULL || world_pos == NULL) {
		return in;
	}

	f32  radius    = fmaxf(nodes_mesh_value(node, 4), 0.0f) * HAIR_RADIUS_SCALE;
	f32  curl      = fminf(fmaxf(nodes_mesh_value(node, 7), 0.0f), HAIR_MAX_CURL);
	i32  shape     = node->buttons->length > 0 ? nodes_mesh_button(node, 0) : 0; // 0 = 3-sided tube, 1 = ribbon
	bool keep_mesh = node->buttons->length > 1 ? nodes_mesh_button(node, 1) > 0 : true;
	i32  ns        = hr->strand_count;
	i32  gc        = hr->guide_count;
	i32  vps       = hr->verts_per_strand;
	i32  segs      = vps - 1;
	i32  rsegs     = segs;
	if (curl > 0.02f) {
		i32 target = (i32)ceilf((1.5f + 5.5f * curl) * 8.0f);
		if (target > HAIR_MAX_RENDER_SEGS)
			target = HAIR_MAX_RENDER_SEGS;
		i32 budget = math_max(600000 / math_max(ns, 1), segs);
		if (target > budget)
			target = budget;
		if (target > rsegs)
			rsegs = target;
	}

	i32 strand_vc = shape == 0 ? (3 * rsegs + 1) : (2 * (rsegs + 1));
	i32 strand_ic = shape == 0 ? ((6 * (rsegs - 1) + 3) * 3) : (2 * rsegs * 3);
	i32 base_vc   = keep_mesh ? in->vertex_count : 0;
	i32 base_ic   = keep_mesh ? in->index_count : 0;

	mesh_geo_t *g = ops_geo_create_uninit(base_vc + ns * strand_vc, base_ic + ns * strand_ic);
	if (keep_mesh) {
		nodes_mesh_geo_copy_into(g, in, 0, 0);
	}

	mat4_t mw   = o->base->transform->world;
	mat4_t inv  = mat4_inv(mw);
	bool   flip = mat4_determinant(inv) < 0.0f;
	f32    sx   = sqrtf(mw.m[0] * mw.m[0] + mw.m[1] * mw.m[1] + mw.m[2] * mw.m[2]);
	f32    sy   = sqrtf(mw.m[4] * mw.m[4] + mw.m[5] * mw.m[5] + mw.m[6] * mw.m[6]);
	f32    sz   = sqrtf(mw.m[8] * mw.m[8] + mw.m[9] * mw.m[9] + mw.m[10] * mw.m[10]);
	f32    ws   = fmaxf((sx + sy + sz) / 3.0f, 1e-4f);

	f32 *guide_lpts = malloc(sizeof(f32) * (size_t)gc * (size_t)vps * 3);
	for (i32 i = 0; i < gc * vps; i++) {
		hair_mat4_pt(&inv, &world_pos[i * 3], &guide_lpts[i * 3]);
	}

	bool use_in_roots  = in->vertex_count == hr->input_vc && in->index_count == hr->input_ic;
	bool use_sdf_push  = hr->sim != NULL && hr->sim->has_scalp_sdf && hr->sim->scalp_sdf != NULL && o->data->_->skin_blob == NULL;
	bool use_world_sdf = hr->sim != NULL && hr->sim->has_world_sdf && hr->sim->world_sdf != NULL;
	f32  local_min_d   = hr->sim != NULL ? hr->sim->thickness / ws : radius * 1.5f;
	f32  world_min_d   = hr->sim != NULL ? hr->sim->thickness : radius * ws * 1.5f;
	f32  child_dca     = cosf(3.14159265f / (f32)segs);
	f32  child_dsa     = sinf(3.14159265f / (f32)segs);

	hair_mesh_job_t tmpl    = {hr,     in,   guide_lpts,  g,           mw,        inv,       base_vc, base_ic,      strand_vc,    strand_ic,     rsegs, shape,
	                           radius, curl, local_min_d, world_min_d, child_dca, child_dsa, flip,    use_in_roots, use_sdf_push, use_world_sdf, 0,     ns};
	i32             threads = ns >= 256 ? iron_hardware_threads() : 1;
	if (threads > HAIR_MESH_MAX_THREADS)
		threads = HAIR_MESH_MAX_THREADS;
	if (threads <= 1) {
		hair_mesh_worker(&tmpl);
	}
	else {
		hair_mesh_job_t jobs[HAIR_MESH_MAX_THREADS];
		iron_thread_t   workers[HAIR_MESH_MAX_THREADS];
		for (i32 ti = 0; ti < threads; ti++) {
			jobs[ti]       = tmpl;
			jobs[ti].start = (i32)((i64)ns * ti / threads);
			jobs[ti].end   = (i32)((i64)ns * (ti + 1) / threads);
			if (ti > 0) {
				iron_thread_init(&workers[ti], hair_mesh_worker, &jobs[ti]);
			}
		}
		hair_mesh_worker(&jobs[0]);
		for (i32 ti = 1; ti < threads; ti++) {
			iron_thread_wait_and_destroy(&workers[ti]);
		}
	}

	free(guide_lpts);
	ops_geo_free(in);
	return g;
}

void mesh_hair_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_mesh_modifier, _tr("Hair"), "MESH_HAIR", 0xff4982a0, "MESH");
	nodes_mesh_def_button(n, _tr("Shape"), "ENUM", 0, "Tube\nRibbon");
	nodes_mesh_def_button(n, _tr("Keep Mesh"), "BOOL", 1, NULL);
	nodes_mesh_def_button(n, _tr("Rest Pose"), "BOOL", 1, NULL);
	nodes_mesh_def_mesh(n);
	nodes_mesh_def_value(n, _tr("Count"), 512, 1, HAIR_MAX_STRANDS, 1);
	nodes_mesh_def_value(n, _tr("Segments"), 8, 2, HAIR_MAX_SEGMENTS, 1);
	nodes_mesh_def_value(n, _tr("Length"), 0.3, 0.01, 5.0, 100);
	nodes_mesh_def_value(n, _tr("Radius"), 0.5, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Stiffness"), 0.3, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Damping"), 0.2, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Curl"), 0.1, 0.0, HAIR_MAX_CURL, 100);
	nodes_mesh_def_value(n, _tr("Volume"), 0.25, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Density"), 1.0, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Seed"), 1, 0, 1000, 1);
	nodes_mesh_def_value(n, _tr("Adhesion"), 0.5, 0.0, 1.0, 100);
	any_map_set(nodes_mesh_node_evals, "MESH_HAIR", mesh_hair_node_eval);
}
