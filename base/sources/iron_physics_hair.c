#ifdef WITH_PHYSICS

#include "iron_gpu.h"
#include "iron_physics.h"
#include "iron_system.h"
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

buffer_t *iron_load_blob(char *file);
void      iron_delete_blob(buffer_t *buffer);

#define HAIR_SUBSTEPS  6
#define HAIR_GPU_SLOTS 16
#define HAIR_HGRID_RES 24
#define HAIR_OCEAN_MAX 128
#define HAIR_ACC_SCALE 16384.0f

enum {
	HAIR_S_POS       = 0,
	HAIR_S_PREV      = 1,
	HAIR_S_VEL       = 2,
	HAIR_S_REST      = 3,
	HAIR_S_ROOT      = 4,
	HAIR_S_BODIES    = 5,
	HAIR_S_BACC      = 6,
	HAIR_S_FIELDS    = 7,
	HAIR_S_SCALP_SDF = 8,
	HAIR_S_WORLD_SDF = 9,
	HAIR_S_OCEAN     = 10,
	HAIR_S_EXT       = 11,
	HAIR_S_HGRID     = 12,
};

enum {
	HAIR_K_STEP        = 0,
	HAIR_K_HGRID_CLEAR = 1,
	HAIR_K_HGRID_SPLAT = 2,
};

typedef struct {
	uint32_t op[4];
	uint32_t counts[4];
	uint32_t flags[4];
	uint32_t sdims[4];
	float    grav[4];
	float    params[4];
	float    params2[4];
	float    params3[4];
	float    scalp0[4];
	float    world0[4];
	float    ocean0[4];
	float    ocean1[4];
	float    hgrid0[4];
	float    sinv0[4];
	float    sinv1[4];
	float    sinv2[4];
} hair_gpu_const_t;

typedef struct {
	void    *buffer;
	uint32_t slots[HAIR_GPU_SLOTS];
	int      scalp_uploaded;
	int      world_uploaded;
	float   *body_rows;
	void   **bodies;
	float   *field_rows;
	float   *ext_rows;
	int32_t *bacc;
} hair_gpu_t;

static void *hair_gpu_kernel = NULL;
static int   hair_gpu_state  = 0; // 0 untried, 1 ready, 2 unavailable

static void hair_qrot(const float *q, const float *v, float *out) {
	float tx = 2.0f * (q[1] * v[2] - q[2] * v[1]);
	float ty = 2.0f * (q[2] * v[0] - q[0] * v[2]);
	float tz = 2.0f * (q[0] * v[1] - q[1] * v[0]);
	out[0]   = v[0] + q[3] * tx + (q[1] * tz - q[2] * ty);
	out[1]   = v[1] + q[3] * ty + (q[2] * tx - q[0] * tz);
	out[2]   = v[2] + q[3] * tz + (q[0] * ty - q[1] * tx);
}

// Closest point on triangle (a, b, c) to point p with barycentric weights
static void hair_closest_pt_tri(const float p[3], const float a[3], const float b[3], const float c[3], float q[3], float bary[3]) {
	float ab[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
	float ac[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
	float ap[3] = {p[0] - a[0], p[1] - a[1], p[2] - a[2]};
	float d1    = ab[0] * ap[0] + ab[1] * ap[1] + ab[2] * ap[2];
	float d2    = ac[0] * ap[0] + ac[1] * ap[1] + ac[2] * ap[2];
	if (d1 <= 0.0f && d2 <= 0.0f) {
		q[0]    = a[0];
		q[1]    = a[1];
		q[2]    = a[2];
		bary[0] = 1.0f;
		bary[1] = 0.0f;
		bary[2] = 0.0f;
		return;
	}
	float bp[3] = {p[0] - b[0], p[1] - b[1], p[2] - b[2]};
	float d3    = ab[0] * bp[0] + ab[1] * bp[1] + ab[2] * bp[2];
	float d4    = ac[0] * bp[0] + ac[1] * bp[1] + ac[2] * bp[2];
	if (d3 >= 0.0f && d4 <= d3) {
		q[0]    = b[0];
		q[1]    = b[1];
		q[2]    = b[2];
		bary[0] = 0.0f;
		bary[1] = 1.0f;
		bary[2] = 0.0f;
		return;
	}
	float vc = d1 * d4 - d3 * d2;
	if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f) {
		float v = d1 / (d1 - d3);
		q[0]    = a[0] + v * ab[0];
		q[1]    = a[1] + v * ab[1];
		q[2]    = a[2] + v * ab[2];
		bary[0] = 1.0f - v;
		bary[1] = v;
		bary[2] = 0.0f;
		return;
	}
	float cp[3] = {p[0] - c[0], p[1] - c[1], p[2] - c[2]};
	float d5    = ab[0] * cp[0] + ab[1] * cp[1] + ab[2] * cp[2];
	float d6    = ac[0] * cp[0] + ac[1] * cp[1] + ac[2] * cp[2];
	if (d6 >= 0.0f && d5 <= d6) {
		q[0]    = c[0];
		q[1]    = c[1];
		q[2]    = c[2];
		bary[0] = 0.0f;
		bary[1] = 0.0f;
		bary[2] = 1.0f;
		return;
	}
	float vb = d5 * d2 - d1 * d6;
	if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f) {
		float w = d2 / (d2 - d6);
		q[0]    = a[0] + w * ac[0];
		q[1]    = a[1] + w * ac[1];
		q[2]    = a[2] + w * ac[2];
		bary[0] = 1.0f - w;
		bary[1] = 0.0f;
		bary[2] = w;
		return;
	}
	float va = d3 * d6 - d5 * d4;
	if (va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f) {
		float w = (d4 - d3) / ((d4 - d3) + (d5 - d6));
		q[0]    = b[0] + w * (c[0] - b[0]);
		q[1]    = b[1] + w * (c[1] - b[1]);
		q[2]    = b[2] + w * (c[2] - b[2]);
		bary[0] = 0.0f;
		bary[1] = 1.0f - w;
		bary[2] = w;
		return;
	}
	float denom = 1.0f / fmaxf(va + vb + vc, 1e-12f);
	float v     = vb * denom;
	float w     = vc * denom;
	q[0]        = a[0] + ab[0] * v + ac[0] * w;
	q[1]        = a[1] + ab[1] * v + ac[1] * w;
	q[2]        = a[2] + ab[2] * v + ac[2] * w;
	bary[0]     = 1.0f - v - w;
	bary[1]     = v;
	bary[2]     = w;
}

physics_hair_t *physics_hair_create(int strand_count, int verts_per_strand) {
	if (strand_count <= 0 || verts_per_strand < 2) {
		return NULL;
	}
	physics_hair_t *h   = calloc(1, sizeof(physics_hair_t));
	h->strand_count     = strand_count;
	h->verts_per_strand = verts_per_strand;
	h->total_verts      = strand_count * verts_per_strand;
	h->pos              = calloc((size_t)h->total_verts * 3, sizeof(float));
	h->vel              = calloc((size_t)h->total_verts * 3, sizeof(float));
	h->rest_seg         = calloc((size_t)h->total_verts * 3, sizeof(float));
	h->roots            = calloc((size_t)strand_count * 16, sizeof(float));
	h->stiffness        = 0.3f;
	h->damping          = 0.2f;
	h->friction         = 0.4f;
	h->thickness        = 0.01f;
	h->volume           = 0.25f;
	h->adhesion         = 0.5f;
	h->drag             = 3.0f;
	h->mass             = 0.002f;
	h->max_len          = 0.1f;
	h->scalp_inv_world  = mat4_identity();
	h->scalp_world      = mat4_identity();
	h->scalp_prev_world = mat4_identity();
	h->collider_version = physics_collider_version() - 1;
	return h;
}

static void hair_gpu_destroy(physics_hair_t *h) {
	hair_gpu_t *g = h->gpu;
	if (g == NULL) {
		return;
	}
	if (g->buffer != NULL) {
		gpu_storage_destroy(g->buffer);
	}
	free(g->body_rows);
	free(g->bodies);
	free(g->field_rows);
	free(g->ext_rows);
	free(g->bacc);
	free(g);
	h->gpu = NULL;
}

void physics_hair_destroy(physics_hair_t *h) {
	if (h == NULL) {
		return;
	}
	hair_gpu_destroy(h);
	free(h->pos);
	free(h->vel);
	free(h->rest_seg);
	free(h->roots);
	free(h->scalp_sdf);
	free(h->world_sdf);
	free(h->extra_spheres);
	free(h);
}

// Unified narrow-band + 2-pass Voronoi + 3-axis closed-ray parity SDF builder (dist, nx, ny, nz).
// Accepts either indexed mesh (vpos/vc/ind/nt) or triangle soup (tri_pts/nt).
static void hair_build_sdf_grid(float *out_sdf, int res, const float gmin[3], float span, const float *vpos, int vc, const unsigned int *ind,
                                const float *tri_pts, int nt, int thin_bias, int union_terrain) {
	int   cells = res * res * res;
	float cell  = span / (float)res;
	float invc  = 1.0f / cell;

	float *cn = NULL;
	if (nt > 0) {
		float *best_d2 = malloc(sizeof(float) * (size_t)cells);
		float *cp      = malloc(sizeof(float) * (size_t)cells * 3);
		cn             = malloc(sizeof(float) * (size_t)cells * 3);
		for (int i = 0; i < cells; i++) {
			best_d2[i]    = 1e30f;
			cn[i * 3 + 0] = 0.0f;
			cn[i * 3 + 1] = 0.0f;
			cn[i * 3 + 2] = 1.0f;
		}

		// Angle-weighted geometric vertex normals for indexed meshes (fallback if open mesh / zero gradient)
		float *gnor = NULL;
		if (vpos != NULL && ind != NULL && vc > 0) {
			gnor = calloc((size_t)vc * 3, sizeof(float));
			for (int t = 0; t < nt; t++) {
				unsigned int i0 = ind[t * 3], i1 = ind[t * 3 + 1], i2 = ind[t * 3 + 2];
				if ((int)i0 >= vc || (int)i1 >= vc || (int)i2 >= vc) {
					continue;
				}
				const float *pts[3] = {vpos + i0 * 3, vpos + i1 * 3, vpos + i2 * 3};
				float        e1[3]  = {pts[1][0] - pts[0][0], pts[1][1] - pts[0][1], pts[1][2] - pts[0][2]};
				float        e2[3]  = {pts[2][0] - pts[0][0], pts[2][1] - pts[0][1], pts[2][2] - pts[0][2]};
				float        fn[3]  = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
				float        fl     = sqrtf(fn[0] * fn[0] + fn[1] * fn[1] + fn[2] * fn[2]);
				if (fl < 1e-12f) {
					continue;
				}
				fn[0] /= fl;
				fn[1] /= fl;
				fn[2] /= fl;
				unsigned int idx[3] = {i0, i1, i2};
				for (int k = 0; k < 3; k++) {
					const float *p0 = pts[k], *p1 = pts[(k + 1) % 3], *p2 = pts[(k + 2) % 3];
					float        ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
					float        vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
					float        ul = sqrtf(ux * ux + uy * uy + uz * uz);
					float        vl = sqrtf(vx * vx + vy * vy + vz * vz);
					float        ag = 1.0f;
					if (ul > 1e-12f && vl > 1e-12f) {
						float ca = (ux * vx + uy * vy + uz * vz) / (ul * vl);
						ag       = acosf(ca < -1.0f ? -1.0f : (ca > 1.0f ? 1.0f : ca));
					}
					gnor[idx[k] * 3 + 0] += fn[0] * ag;
					gnor[idx[k] * 3 + 1] += fn[1] * ag;
					gnor[idx[k] * 3 + 2] += fn[2] * ag;
				}
			}
			for (int i = 0; i < vc; i++) {
				float l = sqrtf(gnor[i * 3] * gnor[i * 3] + gnor[i * 3 + 1] * gnor[i * 3 + 1] + gnor[i * 3 + 2] * gnor[i * 3 + 2]);
				if (l > 1e-6f) {
					gnor[i * 3 + 0] /= l;
					gnor[i * 3 + 1] /= l;
					gnor[i * 3 + 2] /= l;
				}
			}
		}

		// Narrow-band exact point-to-triangle splat (3-cell halo with AABB lower-bound skip)
		for (int t = 0; t < nt; t++) {
			const float *a, *b, *c;
			unsigned int i0 = 0, i1 = 0, i2 = 0;
			if (gnor != NULL) {
				i0 = ind[t * 3];
				i1 = ind[t * 3 + 1];
				i2 = ind[t * 3 + 2];
				if ((int)i0 >= vc || (int)i1 >= vc || (int)i2 >= vc) {
					continue;
				}
				a = vpos + i0 * 3;
				b = vpos + i1 * 3;
				c = vpos + i2 * 3;
			}
			else {
				a = tri_pts + t * 9;
				b = a + 3;
				c = a + 6;
			}
			float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
			float e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
			float fn[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
			float fl    = sqrtf(fn[0] * fn[0] + fn[1] * fn[1] + fn[2] * fn[2]);
			if (fl < 1e-12f) {
				continue;
			}
			fn[0] /= fl;
			fn[1] /= fl;
			fn[2] /= fl;

			float tmin[3], tmax[3];
			int   lo[3], hi[3];
			int   skip = 0;
			for (int k = 0; k < 3; k++) {
				tmin[k] = fminf(a[k], fminf(b[k], c[k]));
				tmax[k] = fmaxf(a[k], fmaxf(b[k], c[k]));
				lo[k]   = (int)floorf((tmin[k] - gmin[k]) * invc) - 3;
				hi[k]   = (int)floorf((tmax[k] - gmin[k]) * invc) + 3;
				if (hi[k] < 0 || lo[k] >= res) {
					skip = 1;
					break;
				}
				if (lo[k] < 0)
					lo[k] = 0;
				if (hi[k] >= res)
					hi[k] = res - 1;
			}
			if (skip) {
				continue;
			}
			for (int z = lo[2]; z <= hi[2]; z++) {
				float pz   = gmin[2] + (z + 0.5f) * cell;
				float dz_b = pz < tmin[2] ? tmin[2] - pz : (pz > tmax[2] ? pz - tmax[2] : 0.0f);
				float dz2  = dz_b * dz_b;
				for (int y = lo[1]; y <= hi[1]; y++) {
					float py   = gmin[1] + (y + 0.5f) * cell;
					float dy_b = py < tmin[1] ? tmin[1] - py : (py > tmax[1] ? py - tmax[1] : 0.0f);
					float dyz2 = dz2 + dy_b * dy_b;
					int   row  = res * (y + res * z);
					for (int x = lo[0]; x <= hi[0]; x++) {
						int   ci   = x + row;
						float px   = gmin[0] + (x + 0.5f) * cell;
						float dx_b = px < tmin[0] ? tmin[0] - px : (px > tmax[0] ? px - tmax[0] : 0.0f);
						if (dyz2 + dx_b * dx_b >= best_d2[ci]) {
							continue;
						}
						float p[3] = {px, py, pz}, q[3], bary[3];
						hair_closest_pt_tri(p, a, b, c, q, bary);
						float dx = px - q[0], dy = py - q[1], dz = pz - q[2];
						float d2 = dx * dx + dy * dy + dz * dz;
						if (d2 < best_d2[ci]) {
							best_d2[ci] = d2;
							memcpy(&cp[ci * 3], q, sizeof(float) * 3);
							if (gnor != NULL) {
								float nx = bary[0] * gnor[i0 * 3] + bary[1] * gnor[i1 * 3] + bary[2] * gnor[i2 * 3];
								float ny = bary[0] * gnor[i0 * 3 + 1] + bary[1] * gnor[i1 * 3 + 1] + bary[2] * gnor[i2 * 3 + 1];
								float nz = bary[0] * gnor[i0 * 3 + 2] + bary[1] * gnor[i1 * 3 + 2] + bary[2] * gnor[i2 * 3 + 2];
								float nl = sqrtf(nx * nx + ny * ny + nz * nz);
								if (nl > 1e-6f) {
									cn[ci * 3 + 0] = nx / nl;
									cn[ci * 3 + 1] = ny / nl;
									cn[ci * 3 + 2] = nz / nl;
								}
								else {
									memcpy(&cn[ci * 3], fn, sizeof(float) * 3);
								}
							}
							else {
								memcpy(&cn[ci * 3], fn, sizeof(float) * 3);
							}
						}
					}
				}
			}
		}
		free(gnor);

		// Fast 2-pass 3D Euclidean Voronoi sweep to fill deep interior/exterior voxels
		const int dirs[2] = {1, -1};
		const int sy      = res;
		const int sz      = res * res;
		for (int pass = 0; pass < 2; pass++) {
			int d     = dirs[pass];
			int start = d > 0 ? 0 : res - 1;
			int end   = d > 0 ? res : -1;
			int ox = -d, oy = -d * sy, oz = -d * sz;
			for (int z = start; z != end; z += d) {
				float pz = gmin[2] + (z + 0.5f) * cell;
				for (int y = start; y != end; y += d) {
					float py  = gmin[1] + (y + 0.5f) * cell;
					int   row = sy * y + sz * z;
					for (int x = start; x != end; x += d) {
						float px    = gmin[0] + (x + 0.5f) * cell;
						int   ci    = x + row;
						int   ni[3] = {x != start ? ci + ox : -1, y != start ? ci + oy : -1, z != start ? ci + oz : -1};
						for (int k = 0; k < 3; k++) {
							int n = ni[k];
							if (n < 0 || best_d2[n] >= 1e29f) {
								continue;
							}
							float dx = px - cp[n * 3 + 0], dy = py - cp[n * 3 + 1], dz = pz - cp[n * 3 + 2];
							float d2 = dx * dx + dy * dy + dz * dz;
							if (d2 < best_d2[ci]) {
								best_d2[ci] = d2;
								memcpy(&cp[ci * 3], &cp[n * 3], sizeof(float) * 3);
								memcpy(&cn[ci * 3], &cn[n * 3], sizeof(float) * 3);
							}
						}
					}
				}
			}
		}

		// 3-axis closed-ray triangle parity majority vote for robust inside/outside sign
		uint8_t    *votes      = calloc((size_t)cells, 1);
		uint8_t    *tog        = malloc((size_t)cells);
		uint8_t    *above_tog  = malloc((size_t)res * (size_t)res);
		int         closed_hit = 0, total_hit = 0;
		const float j1[3]      = {1.317e-4f, 1.713e-4f, 1.191e-4f};
		const float j2[3]      = {2.137e-4f, 1.493e-4f, 2.311e-4f};
		const int   strides[3] = {1, res, res * res};
		for (int axis = 0; axis < 3; axis++) {
			int   u_ax = (axis + 1) % 3, v_ax = (axis + 2) % 3;
			int   sw = strides[axis], su = strides[u_ax], sv = strides[v_ax];
			float ju = j1[axis] * cell, jv = j2[axis] * cell;
			memset(tog, 0, (size_t)cells);
			memset(above_tog, 0, (size_t)res * (size_t)res);
			for (int t = 0; t < nt; t++) {
				const float *a, *b, *c;
				if (vpos != NULL && ind != NULL) {
					unsigned int i0 = ind[t * 3], i1 = ind[t * 3 + 1], i2 = ind[t * 3 + 2];
					if ((int)i0 >= vc || (int)i1 >= vc || (int)i2 >= vc) {
						continue;
					}
					a = vpos + i0 * 3;
					b = vpos + i1 * 3;
					c = vpos + i2 * 3;
				}
				else {
					a = tri_pts + t * 9;
					b = a + 3;
					c = a + 6;
				}
				float au = a[u_ax], av = a[v_ax], aw = a[axis];
				float bu = b[u_ax], bv = b[v_ax], bw = b[axis];
				float cu = c[u_ax], cv = c[v_ax], cw = c[axis];
				float area = (bu - au) * (cv - av) - (bv - av) * (cu - au);
				if (fabsf(area) < 1e-12f) {
					continue;
				}
				float inv_area = 1.0f / area;
				int   iu0      = (int)floorf((fminf(au, fminf(bu, cu)) - gmin[u_ax]) * invc);
				int   iu1      = (int)floorf((fmaxf(au, fmaxf(bu, cu)) - gmin[u_ax]) * invc);
				int   iv0      = (int)floorf((fminf(av, fminf(bv, cv)) - gmin[v_ax]) * invc);
				int   iv1      = (int)floorf((fmaxf(av, fmaxf(bv, cv)) - gmin[v_ax]) * invc);
				if (iu1 < 0 || iu0 >= res || iv1 < 0 || iv0 >= res) {
					continue;
				}
				if (iu0 < 0)
					iu0 = 0;
				if (iu1 >= res)
					iu1 = res - 1;
				if (iv0 < 0)
					iv0 = 0;
				if (iv1 >= res)
					iv1 = res - 1;
				float dw0_du = (bv - cv) * inv_area * cell;
				float dw1_du = (cv - av) * inv_area * cell;
				float pu0    = gmin[u_ax] + (iu0 + 0.5f) * cell + ju;
				for (int iv = iv0; iv <= iv1; iv++) {
					float pv  = gmin[v_ax] + (iv + 0.5f) * cell + jv;
					float w0  = ((bu - pu0) * (cv - pv) - (bv - pv) * (cu - pu0)) * inv_area;
					float w1  = ((cu - pu0) * (av - pv) - (cv - pv) * (au - pu0)) * inv_area;
					int   bv0 = iv * sv;
					for (int iu = iu0; iu <= iu1; iu++, w0 += dw0_du, w1 += dw1_du) {
						float w2 = 1.0f - w0 - w1;
						if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
							float pw = w0 * aw + w1 * bw + w2 * cw;
							int   iw = (int)floorf((pw - gmin[axis]) * invc - 0.5f) + 1;
							if (iw < 0)
								iw = 0;
							if (iw < res) {
								tog[bv0 + iu * su + iw * sw] ^= 1;
							}
							else {
								above_tog[iu + res * iv] ^= 1;
							}
						}
					}
				}
			}
			for (int iv = 0; iv < res; iv++) {
				int bv0 = iv * sv;
				for (int iu = 0; iu < res; iu++) {
					int     base  = bv0 + iu * su;
					uint8_t total = above_tog[iu + res * iv];
					uint8_t any   = total;
					for (int iw = 0; iw < res; iw++) {
						uint8_t tv = tog[base + iw * sw];
						total ^= tv;
						any |= tv;
					}
					if (!any) {
						continue;
					}
					total_hit++;
					if (total != 0) {
						continue;
					}
					closed_hit++;
					uint8_t cur = 0;
					for (int iw = 0; iw < res; iw++) {
						int ci = base + iw * sw;
						cur ^= tog[ci];
						votes[ci] += cur;
					}
				}
			}
		}
		free(tog);
		free(above_tog);

		int inside_cnt = 0;
		for (int i = 0; i < cells; i++) {
			if (votes[i] >= 2) {
				inside_cnt++;
			}
		}
		int use_parity = inside_cnt > 0 && closed_hit * 2 >= total_hit;
		for (int z = 0; z < res; z++) {
			float pz = gmin[2] + (z + 0.5f) * cell;
			for (int y = 0; y < res; y++) {
				float py  = gmin[1] + (y + 0.5f) * cell;
				int   row = res * (y + res * z);
				for (int x = 0; x < res; x++) {
					float px   = gmin[0] + (x + 0.5f) * cell;
					int   ci   = x + row;
					float dist = best_d2[ci] < 1e29f ? sqrtf(best_d2[ci]) : span;
					float sgn;
					if (use_parity) {
						sgn = votes[ci] >= 2 ? -1.0f : 1.0f;
					}
					else {
						float dx = px - cp[ci * 3 + 0], dy = py - cp[ci * 3 + 1], dz = pz - cp[ci * 3 + 2];
						sgn = (dx * cn[ci * 3 + 0] + dy * cn[ci * 3 + 1] + dz * cn[ci * 3 + 2]) < 0.0f ? -1.0f : 1.0f;
					}
					out_sdf[ci * 4] = dist * sgn;
				}
			}
		}

		// Preserve thin solid features (< 1 cell thick, e.g. pointy ears) where no voxel center lands inside
		if (thin_bias && use_parity) {
			uint8_t *thin = calloc((size_t)cells, 1);
			for (int z = 1; z < res - 1; z++) {
				for (int y = 1; y < res - 1; y++) {
					int row = sy * y + sz * z;
					for (int x = 1; x < res - 1; x++) {
						int ci = x + row;
						if (votes[ci] >= 2 || out_sdf[ci * 4] >= 0.48f * cell) {
							continue;
						}
						if (votes[ci - 1] < 2 && votes[ci + 1] < 2 && votes[ci - sy] < 2 && votes[ci + sy] < 2 && votes[ci - sz] < 2 && votes[ci + sz] < 2) {
							thin[ci] = 1;
						}
					}
				}
			}
			for (int i = 0; i < cells; i++) {
				if (thin[i]) {
					out_sdf[i * 4] -= 0.50f * cell;
				}
			}
			free(thin);
		}
		free(votes);
		free(best_d2);
		free(cp);
	}
	else {
		for (int i = 0; i < cells; i++) {
			out_sdf[i * 4] = span;
		}
	}

	if (union_terrain) {
		for (int y = 0; y < res; y++) {
			float py = gmin[1] + (y + 0.5f) * cell;
			for (int x = 0; x < res; x++) {
				float px = gmin[0] + (x + 0.5f) * cell;
				float gz;
				if (!physics_sample_terrain_z(px, py, &gz)) {
					continue;
				}
				for (int z = 0; z < res; z++) {
					float pz = gmin[2] + (z + 0.5f) * cell;
					int   ci = x + res * (y + res * z);
					float td = pz - gz;
					if (td < out_sdf[ci * 4]) {
						out_sdf[ci * 4] = td;
					}
				}
			}
		}
	}

	// Smooth central-difference outward gradient
	const int sy = res;
	const int sz = res * res;
	for (int z = 0; z < res; z++) {
		int zm = (z > 0 ? z - 1 : 0) * sz, zp = (z < res - 1 ? z + 1 : res - 1) * sz;
		for (int y = 0; y < res; y++) {
			int ym = (y > 0 ? y - 1 : 0) * sy, yp = (y < res - 1 ? y + 1 : res - 1) * sy;
			int yz = y * sy + z * sz;
			for (int x = 0; x < res; x++) {
				int   xm = x > 0 ? x - 1 : 0, xp = x < res - 1 ? x + 1 : res - 1;
				int   ci = x + yz;
				float gx = out_sdf[(xp + yz) * 4] - out_sdf[(xm + yz) * 4];
				float gy = out_sdf[(x + yp + z * sz) * 4] - out_sdf[(x + ym + z * sz) * 4];
				float gz = out_sdf[(x + y * sy + zp) * 4] - out_sdf[(x + y * sy + zm) * 4];
				float gl = sqrtf(gx * gx + gy * gy + gz * gz);
				if (gl > 1e-6f) {
					out_sdf[ci * 4 + 1] = gx / gl;
					out_sdf[ci * 4 + 2] = gy / gl;
					out_sdf[ci * 4 + 3] = gz / gl;
				}
				else if (cn != NULL) {
					out_sdf[ci * 4 + 1] = cn[ci * 3 + 0];
					out_sdf[ci * 4 + 2] = cn[ci * 3 + 1];
					out_sdf[ci * 4 + 3] = cn[ci * 3 + 2];
				}
				else {
					out_sdf[ci * 4 + 1] = 0.0f;
					out_sdf[ci * 4 + 2] = 0.0f;
					out_sdf[ci * 4 + 3] = 1.0f;
				}
			}
		}
	}
	free(cn);
}

// Builds a cubic local-space SDF (dist, nx, ny, nz) from the pre-hair scalp mesh once at reset
void physics_hair_build_scalp_sdf(physics_hair_t *h, const float *pos, int vertex_count, const unsigned int *ind, int index_count) {
	if (h == NULL || pos == NULL || ind == NULL || vertex_count < 3 || index_count < 3) {
		return;
	}
	float mn[3] = {FLT_MAX, FLT_MAX, FLT_MAX};
	float mx[3] = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
	for (int i = 0; i < vertex_count; i++) {
		for (int a = 0; a < 3; a++) {
			mn[a] = fminf(mn[a], pos[i * 3 + a]);
			mx[a] = fmaxf(mx[a], pos[i * 3 + a]);
		}
	}
	float extent = fmaxf(mx[0] - mn[0], fmaxf(mx[1] - mn[1], mx[2] - mn[2]));
	if (extent < 1e-6f) {
		return;
	}
	float pad  = extent * 0.2f + 0.02f;
	float span = extent + pad * 2.0f;
	int   res  = PHYSICS_HAIR_SDF_RES;
	for (int a = 0; a < 3; a++) {
		h->scalp_min[a] = (mn[a] + mx[a]) * 0.5f - span * 0.5f;
	}
	h->scalp_inv_cell = (float)res / span;

	if (h->scalp_sdf == NULL) {
		h->scalp_sdf = malloc(sizeof(float) * (size_t)res * res * res * 4);
	}
	hair_build_sdf_grid(h->scalp_sdf, res, h->scalp_min, span, pos, vertex_count, ind, NULL, index_count / 3, 1, 0);
	h->has_scalp_sdf = 1;
	if (h->gpu != NULL) {
		((hair_gpu_t *)h->gpu)->scalp_uploaded = 0;
	}
}

// Fast early-out trilinear SDF sampler: returns 1 and writes (dist, nx, ny, nz) only if dist < max_d
static int hair_sample_sdf_grid(const float *sdf, int res, const float gmin[3], float inv_cell, const float p[3], float max_d, float out[4]) {
	float fx = (p[0] - gmin[0]) * inv_cell - 0.5f;
	float fy = (p[1] - gmin[1]) * inv_cell - 0.5f;
	float fz = (p[2] - gmin[2]) * inv_cell - 0.5f;
	float m  = (float)(res - 1);
	if (fx < 0.0f || fy < 0.0f || fz < 0.0f || fx >= m || fy >= m || fz >= m) {
		return 0;
	}
	int ix = (int)fx;
	if (ix > res - 2)
		ix = res - 2;
	int iy = (int)fy;
	if (iy > res - 2)
		iy = res - 2;
	int iz = (int)fz;
	if (iz > res - 2)
		iz = res - 2;
	int sy   = res;
	int sz   = res * res;
	int i000 = (ix + sy * (iy + sy * iz)) * 4;
	// Lipschitz-1 (+ 0.5 cell thin-shell bias) single-load skip for points far from surface
	if (sdf[i000] * inv_cell >= max_d * inv_cell + 2.3f) {
		return 0;
	}
	float tx   = fx - (float)ix;
	float ty   = fy - (float)iy;
	float tz   = fz - (float)iz;
	int   i100 = i000 + 4;
	int   i010 = i000 + sy * 4;
	int   i110 = i010 + 4;
	int   i001 = i000 + sz * 4;
	int   i101 = i001 + 4;
	int   i011 = i001 + sy * 4;
	int   i111 = i011 + 4;
	float x00  = sdf[i000] + (sdf[i100] - sdf[i000]) * tx;
	float x10  = sdf[i010] + (sdf[i110] - sdf[i010]) * tx;
	float x01  = sdf[i001] + (sdf[i101] - sdf[i001]) * tx;
	float x11  = sdf[i011] + (sdf[i111] - sdf[i011]) * tx;
	float d    = (x00 + (x10 - x00) * ty) * (1.0f - tz) + (x01 + (x11 - x01) * ty) * tz;
	if (d >= max_d) {
		return 0;
	}
	out[0] = d;
	for (int k = 1; k < 4; k++) {
		float nx00 = sdf[i000 + k] + (sdf[i100 + k] - sdf[i000 + k]) * tx;
		float nx10 = sdf[i010 + k] + (sdf[i110 + k] - sdf[i010 + k]) * tx;
		float nx01 = sdf[i001 + k] + (sdf[i101 + k] - sdf[i001 + k]) * tx;
		float nx11 = sdf[i011 + k] + (sdf[i111 + k] - sdf[i011 + k]) * tx;
		float ny0  = nx00 + (nx10 - nx00) * ty;
		float ny1  = nx01 + (nx11 - nx01) * ty;
		out[k]     = ny0 + (ny1 - ny0) * tz;
	}
	return 1;
}

int physics_hair_sample_scalp_sdf(const physics_hair_t *h, const float pl[3], float max_d, float out[4]) {
	if (h == NULL || !h->has_scalp_sdf || h->scalp_sdf == NULL) {
		return 0;
	}
	return hair_sample_sdf_grid(h->scalp_sdf, PHYSICS_HAIR_SDF_RES, h->scalp_min, h->scalp_inv_cell, pl, max_d, out);
}

int physics_hair_sample_world_sdf(const physics_hair_t *h, const float pw[3], float max_d, float out[4]) {
	if (h == NULL || !h->has_world_sdf || h->world_sdf == NULL) {
		return 0;
	}
	return hair_sample_sdf_grid(h->world_sdf, PHYSICS_HAIR_WORLD_SDF_RES, h->world_min, h->world_inv_cell, pw, max_d, out);
}

static void hair_update_world_sdf(physics_hair_t *h, const float mn[3], const float mx[3], float max_len);

static void hair_push_init_pt(const physics_hair_t *h, const mat4_t *inv, float inv_scale_bound, float p[3], float min_d) {
	if (h->has_scalp_sdf && h->scalp_sdf != NULL) {
		float pl[3] = {
		    inv->m[0] * p[0] + inv->m[4] * p[1] + inv->m[8] * p[2] + inv->m[12],
		    inv->m[1] * p[0] + inv->m[5] * p[1] + inv->m[9] * p[2] + inv->m[13],
		    inv->m[2] * p[0] + inv->m[6] * p[1] + inv->m[10] * p[2] + inv->m[14],
		};
		float sd[4];
		if (physics_hair_sample_scalp_sdf(h, pl, min_d * inv_scale_bound, sd)) {
			float nll = sqrtf(sd[1] * sd[1] + sd[2] * sd[2] + sd[3] * sd[3]);
			if (nll > 1e-6f) {
				float lx = sd[1] / nll, ly = sd[2] / nll, lz = sd[3] / nll;
				float nx = inv->m[0] * lx + inv->m[1] * ly + inv->m[2] * lz;
				float ny = inv->m[4] * lx + inv->m[5] * ly + inv->m[6] * lz;
				float nz = inv->m[8] * lx + inv->m[9] * ly + inv->m[10] * lz;
				float nl = sqrtf(nx * nx + ny * ny + nz * nz);
				if (nl > 1e-6f) {
					float dist_w = sd[0] / nl;
					if (dist_w < min_d) {
						float pen = min_d - dist_w;
						p[0] += (nx / nl) * pen;
						p[1] += (ny / nl) * pen;
						p[2] += (nz / nl) * pen;
					}
				}
			}
		}
	}
	if (h->has_world_sdf && h->world_sdf != NULL) {
		float wd[4];
		if (physics_hair_sample_world_sdf(h, p, min_d, wd)) {
			float wnll = sqrtf(wd[1] * wd[1] + wd[2] * wd[2] + wd[3] * wd[3]);
			if (wnll > 1e-6f) {
				float pen = min_d - wd[0];
				p[0] += (wd[1] / wnll) * pen;
				p[1] += (wd[2] / wnll) * pen;
				p[2] += (wd[3] / wnll) * pen;
			}
		}
	}
}

void physics_hair_set_roots(physics_hair_t *h, const float *root_pos, const float *root_quat, float frame_dt, int reset) {
	if (h == NULL || root_pos == NULL || root_quat == NULL) {
		return;
	}
	int    segs            = h->verts_per_strand;
	mat4_t inv             = h->scalp_inv_world;
	float  inv_scale_bound = sqrtf(inv.m[0] * inv.m[0] + inv.m[1] * inv.m[1] + inv.m[2] * inv.m[2] + inv.m[4] * inv.m[4] + inv.m[5] * inv.m[5] +
	                               inv.m[6] * inv.m[6] + inv.m[8] * inv.m[8] + inv.m[9] * inv.m[9] + inv.m[10] * inv.m[10]);

	if (reset) {
		float mn[3]   = {FLT_MAX, FLT_MAX, FLT_MAX};
		float mx[3]   = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
		float max_len = 0.1f;
		for (int s = 0; s < h->strand_count; s++) {
			const float *rp = &root_pos[s * 3];
			for (int a = 0; a < 3; a++) {
				if (rp[a] < mn[a])
					mn[a] = rp[a];
				if (rp[a] > mx[a])
					mx[a] = rp[a];
			}
			float sl = h->roots[s * 16 + 3] * (float)(segs - 1);
			if (sl > max_len)
				max_len = sl;
		}
		h->max_len = max_len;
		if (physics_has_static_surface(h->ignore_body)) {
			int cv = physics_collider_version();
			if (h->collider_version != cv || !h->has_world_sdf) {
				h->collider_version = cv;
				hair_update_world_sdf(h, mn, mx, max_len);
			}
		}
	}

	int has_any_sdf = (h->has_scalp_sdf && h->scalp_sdf != NULL) || (h->has_world_sdf && h->world_sdf != NULL);
	for (int s = 0; s < h->strand_count; s++) {
		float *r = &h->roots[s * 16];
		if (reset) {
			memcpy(&r[0], &root_pos[s * 3], sizeof(float) * 3);
			memcpy(&r[4], &root_pos[s * 3], sizeof(float) * 3);
			r[7] = frame_dt > 1e-5f ? frame_dt : (1.0f / 60.0f);
			memcpy(&r[8], &root_quat[s * 4], sizeof(float) * 4);
			memcpy(&r[12], &root_quat[s * 4], sizeof(float) * 4);

			int base = s * segs;
			memcpy(&h->pos[base * 3], &root_pos[s * 3], sizeof(float) * 3);
			memset(&h->vel[base * 3], 0, sizeof(float) * 3 * (size_t)segs);
			for (int j = 1; j < segs; j++) {
				int   vi = base + j;
				float seg_w[3];
				hair_qrot(&root_quat[s * 4], &h->rest_seg[vi * 3], seg_w);
				h->pos[vi * 3 + 0] = h->pos[(vi - 1) * 3 + 0] + seg_w[0];
				h->pos[vi * 3 + 1] = h->pos[(vi - 1) * 3 + 1] + seg_w[1];
				h->pos[vi * 3 + 2] = h->pos[(vi - 1) * 3 + 2] + seg_w[2];
				if (has_any_sdf) {
					hair_push_init_pt(h, &inv, inv_scale_bound, &h->pos[vi * 3], j == 1 ? h->thickness * 0.35f : h->thickness);
				}
			}
			// Relax segment lengths and scalp/world SDF clearance so frame 0 starts cleanly outside colliders
			if (has_any_sdf && r[3] > 1e-6f) {
				float sl = r[3];
				for (int iter = 0; iter < 8; iter++) {
					for (int j = 1; j < segs; j++) {
						float *pa = &h->pos[(base + j - 1) * 3];
						float *pb = &h->pos[(base + j) * 3];
						float  dx = pb[0] - pa[0], dy = pb[1] - pa[1], dz = pb[2] - pa[2];
						float  dl = sqrtf(dx * dx + dy * dy + dz * dz);
						if (dl > 1e-6f) {
							float err = (dl - sl) / dl;
							if (j == 1) {
								pb[0] -= dx * err;
								pb[1] -= dy * err;
								pb[2] -= dz * err;
							}
							else {
								float c = err * 0.5f;
								pa[0] += dx * c;
								pa[1] += dy * c;
								pa[2] += dz * c;
								pb[0] -= dx * c;
								pb[1] -= dy * c;
								pb[2] -= dz * c;
							}
						}
					}
					for (int j = 1; j < segs; j++) {
						hair_push_init_pt(h, &inv, inv_scale_bound, &h->pos[(base + j) * 3], j == 1 ? h->thickness * 0.35f : h->thickness);
						if (j >= 2) {
							float *pa     = &h->pos[(base + j - 1) * 3];
							float *pb     = &h->pos[(base + j) * 3];
							float  pm[3]  = {(pa[0] + pb[0]) * 0.5f, (pa[1] + pb[1]) * 0.5f, (pa[2] + pb[2]) * 0.5f};
							float  org[3] = {pm[0], pm[1], pm[2]};
							hair_push_init_pt(h, &inv, inv_scale_bound, pm, h->thickness);
							pa[0] += pm[0] - org[0];
							pa[1] += pm[1] - org[1];
							pa[2] += pm[2] - org[2];
							pb[0] += pm[0] - org[0];
							pb[1] += pm[1] - org[1];
							pb[2] += pm[2] - org[2];
						}
					}
				}
			}
		}
		else {
			memcpy(&r[0], &r[4], sizeof(float) * 3);
			memcpy(&r[4], &root_pos[s * 3], sizeof(float) * 3);
			r[7] = frame_dt > 1e-5f ? frame_dt : (1.0f / 60.0f);
			memcpy(&r[8], &r[12], sizeof(float) * 4);
			memcpy(&r[12], &root_quat[s * 4], sizeof(float) * 4);
		}
	}
}

void physics_hair_reset_extra_spheres(physics_hair_t *h) {
	if (h != NULL) {
		h->extra_count = 0;
	}
}

void physics_hair_add_extra_sphere(physics_hair_t *h, vec4_t pos, float radius, vec4_t vel) {
	if (h == NULL || radius <= 0.0f) {
		return;
	}
	if (h->extra_count >= h->extra_cap) {
		h->extra_cap     = h->extra_cap == 0 ? 64 : h->extra_cap * 2;
		h->extra_spheres = realloc(h->extra_spheres, sizeof(float) * 7 * (size_t)h->extra_cap);
	}
	float *e = &h->extra_spheres[h->extra_count++ * 7];
	e[0]     = pos.x;
	e[1]     = pos.y;
	e[2]     = pos.z;
	e[3]     = radius;
	e[4]     = vel.x;
	e[5]     = vel.y;
	e[6]     = vel.z;
}

static void hair_gpu_run(physics_hair_t *h, hair_gpu_const_t *k, int kernel, int items, int substep) {
	if (items <= 0) {
		return;
	}
	hair_gpu_t *g      = h->gpu;
	uint32_t    groups = (uint32_t)(items + 63) / 64;
	uint32_t    gx     = groups < 32768 ? groups : 32768;
	k->op[0]           = (uint32_t)kernel;
	k->op[1]           = (uint32_t)items;
	k->op[2]           = gx * 64;
	k->op[3]           = (uint32_t)substep;
	gpu_kernel_dispatch(hair_gpu_kernel, g->buffer, k, sizeof(*k), gx, (groups + gx - 1) / gx);
}

static bool hair_gpu_create(physics_hair_t *h) {
	if (hair_gpu_state == 0) {
		hair_gpu_state = 2;
		char path[512];
		snprintf(path, sizeof(path), "%sgpu_hair%s", data_path(), sys_shader_ext());
		buffer_t *shader = iron_load_blob(path);
		if (shader != NULL) {
			hair_gpu_kernel = gpu_kernel_create(shader->buffer, (int)shader->length);
			hair_gpu_state  = hair_gpu_kernel != NULL ? 1 : 2;
			iron_delete_blob(shader);
		}
	}
	if (hair_gpu_state != 1) {
		return false;
	}

	hair_gpu_t *g     = calloc(1, sizeof(hair_gpu_t));
	uint64_t    tv    = (uint64_t)h->total_verts;
	uint64_t    ns    = (uint64_t)h->strand_count;
	uint64_t    sdfn  = (uint64_t)PHYSICS_HAIR_SDF_RES * PHYSICS_HAIR_SDF_RES * PHYSICS_HAIR_SDF_RES;
	uint64_t    wsdfn = (uint64_t)PHYSICS_HAIR_WORLD_SDF_RES * PHYSICS_HAIR_WORLD_SDF_RES * PHYSICS_HAIR_WORLD_SDF_RES;
	uint64_t    hgn   = (uint64_t)HAIR_HGRID_RES * HAIR_HGRID_RES * HAIR_HGRID_RES;
	uint64_t    ocn   = (uint64_t)HAIR_OCEAN_MAX * HAIR_OCEAN_MAX;

	uint64_t sizes[13] = {
	    tv * 3,                                 // S_POS
	    tv * 3,                                 // S_PREV
	    tv * 3,                                 // S_VEL
	    tv * 3,                                 // S_REST
	    ns * 16,                                // S_ROOT
	    (uint64_t)PHYSICS_HAIR_MAX_BODIES * 20, // S_BODIES
	    (uint64_t)PHYSICS_HAIR_MAX_BODIES * 6,  // S_BACC
	    (uint64_t)PHYSICS_HAIR_MAX_FIELDS * 8,  // S_FIELDS
	    sdfn * 4,                               // S_SCALP_SDF
	    wsdfn * 4,                              // S_WORLD_SDF
	    ocn * 4,                                // S_OCEAN
	    tv * 4,                                 // S_EXT
	    hgn * 4,                                // S_HGRID
	};

	uint64_t at = HAIR_GPU_SLOTS;
	for (int i = 0; i < 13; i++) {
		g->slots[i] = (uint32_t)at;
		at += sizes[i];
	}
	g->buffer = gpu_storage_create(at * 4);
	if (g->buffer == NULL) {
		free(g);
		return false;
	}
	g->body_rows  = calloc(PHYSICS_HAIR_MAX_BODIES * 20, sizeof(float));
	g->bodies     = calloc(PHYSICS_HAIR_MAX_BODIES, sizeof(void *));
	g->field_rows = calloc(PHYSICS_HAIR_MAX_FIELDS * 8, sizeof(float));
	g->ext_rows   = calloc(h->total_verts * 4, sizeof(float));
	g->bacc       = calloc(PHYSICS_HAIR_MAX_BODIES * 6, sizeof(int32_t));
	h->gpu        = g;

	gpu_storage_write(g->buffer, 0, g->slots, sizeof(g->slots));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_POS] * 4, h->pos, tv * 3 * sizeof(float));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_PREV] * 4, h->pos, tv * 3 * sizeof(float));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_VEL] * 4, h->vel, tv * 3 * sizeof(float));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_REST] * 4, h->rest_seg, tv * 3 * sizeof(float));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_ROOT] * 4, h->roots, ns * 16 * sizeof(float));
	return true;
}

typedef struct {
	float *tri_pts;
	int    count;
	int    cap;
	float  mn[3];
	float  mx[3];
} hair_tri_list_t;

static void hair_collect_tri_cb(const float a[3], const float b[3], const float c[3], void *ctx) {
	hair_tri_list_t *tl = (hair_tri_list_t *)ctx;
	if (tl->count >= tl->cap) {
		tl->cap     = tl->cap == 0 ? 1024 : tl->cap * 2;
		tl->tri_pts = realloc(tl->tri_pts, sizeof(float) * 9 * (size_t)tl->cap);
	}
	float *dst = &tl->tri_pts[tl->count++ * 9];
	memcpy(dst + 0, a, sizeof(float) * 3);
	memcpy(dst + 3, b, sizeof(float) * 3);
	memcpy(dst + 6, c, sizeof(float) * 3);
	for (int k = 0; k < 3; k++) {
		float lo = fminf(a[k], fminf(b[k], c[k]));
		float hi = fmaxf(a[k], fmaxf(b[k], c[k]));
		if (lo < tl->mn[k])
			tl->mn[k] = lo;
		if (hi > tl->mx[k])
			tl->mx[k] = hi;
	}
}

// Rebuilds world-space static mesh/terrain signed distance field around hair/colliders only when colliders change
static void hair_update_world_sdf(physics_hair_t *h, const float mn[3], const float mx[3], float max_len) {
	if (!physics_has_static_surface(h->ignore_body)) {
		h->has_world_sdf = 0;
		return;
	}

	hair_tri_list_t tl = {NULL, 0, 0, {FLT_MAX, FLT_MAX, FLT_MAX}, {-FLT_MAX, -FLT_MAX, -FLT_MAX}};
	physics_foreach_static_tri(h->ignore_body, hair_collect_tri_cb, &tl);

	float tz_probe    = 0.0f;
	int   has_terrain = physics_sample_terrain_z((mn[0] + mx[0]) * 0.5f, (mn[1] + mx[1]) * 0.5f, &tz_probe);

	float pad   = max_len * 0.75f + 0.25f;
	float lo[3] = {mn[0] - pad, mn[1] - pad, mn[2] - (max_len * 1.15f + 0.25f)};
	float hi[3] = {mx[0] + pad, mx[1] + pad, mx[2] + pad};
	if (tl.count > 0 && !has_terrain) {
		float tpad = 0.20f;
		for (int a = 0; a < 3; a++) {
			lo[a] = fmaxf(lo[a], tl.mn[a] - tpad);
			hi[a] = fminf(hi[a], tl.mx[a] + tpad);
			if (lo[a] > hi[a]) {
				lo[a] = tl.mn[a] - tpad;
				hi[a] = tl.mx[a] + tpad;
			}
		}
	}
	float span = fmaxf(fmaxf(hi[0] - lo[0], fmaxf(hi[1] - lo[1], hi[2] - lo[2])), 0.25f);
	int   res  = PHYSICS_HAIR_WORLD_SDF_RES;
	for (int a = 0; a < 3; a++) {
		h->world_min[a] = (lo[a] + hi[a]) * 0.5f - span * 0.5f;
	}
	h->world_inv_cell = (float)res / span;

	if (h->world_sdf == NULL) {
		h->world_sdf = malloc(sizeof(float) * (size_t)res * res * res * 4);
	}
	hair_build_sdf_grid(h->world_sdf, res, h->world_min, span, NULL, 0, NULL, tl.tri_pts, tl.count, 0, has_terrain);
	free(tl.tri_pts);

	h->has_world_sdf = 1;
	if (h->gpu != NULL) {
		((hair_gpu_t *)h->gpu)->world_uploaded = 0;
	}
}

// Angular impulse as two opposite impulses a unit apart (matches iron_physics_sim.c)
static void hair_push_body(void *body, vec4_t center, vec4_t impulse, vec4_t torque) {
	if (vec4_dot(impulse, impulse) > 0.0f) {
		physics_body_apply_impulse_at(body, impulse, center);
	}
	float l = vec4_len(torque);
	if (l < 1e-9f) {
		return;
	}
	vec4_t axis = vec4_mult(torque, 1.0f / l);
	vec4_t e    = vec4_norm(vec4_cross(axis, fabsf(axis.x) < 0.9f ? (vec4_t){1.0f, 0.0f, 0.0f, 0.0f} : (vec4_t){0.0f, 1.0f, 0.0f, 0.0f}));
	vec4_t f    = vec4_mult(vec4_cross(torque, e), 0.5f);
	physics_body_apply_impulse_at(body, f, vec4_add(center, e));
	physics_body_apply_impulse_at(body, vec4_mult(f, -1.0f), vec4_sub(center, e));
}

static void hair_compute_bounds(const physics_hair_t *h, float mn[3], float mx[3]) {
	mn[0] = mn[1] = mn[2] = FLT_MAX;
	mx[0] = mx[1] = mx[2] = -FLT_MAX;
	for (int i = 0; i < h->total_verts; i++) {
		const float *p = &h->pos[i * 3];
		if (p[0] < mn[0])
			mn[0] = p[0];
		if (p[1] < mn[1])
			mn[1] = p[1];
		if (p[2] < mn[2])
			mn[2] = p[2];
		if (p[0] > mx[0])
			mx[0] = p[0];
		if (p[1] > mx[1])
			mx[1] = p[1];
		if (p[2] > mx[2])
			mx[2] = p[2];
	}
}

static void hair_fill_hgrid0(const float mn[3], const float mx[3], float max_len, float hgrid0[4]) {
	float hspan = fmaxf(mx[0] - mn[0], fmaxf(mx[1] - mn[1], mx[2] - mn[2])) + max_len * 0.75f + 0.2f;
	float hcell = fmaxf(hspan / (float)(HAIR_HGRID_RES - 2), 0.02f);
	float qcell = powf(2.0f, ceilf(log2f(hcell) * 2.0f) * 0.5f);
	float half  = qcell * (float)HAIR_HGRID_RES * 0.5f;
	hgrid0[0]   = floorf(((mn[0] + mx[0]) * 0.5f - half) / qcell) * qcell;
	hgrid0[1]   = floorf(((mn[1] + mx[1]) * 0.5f - half) / qcell) * qcell;
	hgrid0[2]   = floorf(((mn[2] + mx[2]) * 0.5f - half) / qcell) * qcell;
	hgrid0[3]   = 1.0f / qcell;
}

static bool hair_prepare_frame(physics_hair_t *h, float dt, physics_sim_t *grid, int writeback, hair_gpu_const_t *k, int *out_rigid_count, int *out_has_dyn) {
	if (h->gpu == NULL && !hair_gpu_create(h)) {
		h->failed = 1;
		iron_log("Physics hair: no gpu compute available");
		return false;
	}
	hair_gpu_t *g = h->gpu;

	if (h->has_scalp_sdf && !g->scalp_uploaded) {
		int cells = PHYSICS_HAIR_SDF_RES * PHYSICS_HAIR_SDF_RES * PHYSICS_HAIR_SDF_RES;
		gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_SCALP_SDF] * 4, h->scalp_sdf, (uint64_t)cells * 4 * sizeof(float));
		g->scalp_uploaded = 1;
	}

	int   cv          = physics_collider_version();
	bool  need_bounds = h->volume > 0.001f || h->collider_version != cv;
	float mn[3] = {0}, mx[3] = {0};
	if (need_bounds) {
		hair_compute_bounds(h, mn, mx);
	}
	if (h->collider_version != cv) {
		h->collider_version = cv;
		hair_update_world_sdf(h, mn, mx, h->max_len);
	}
	if (h->has_world_sdf && !g->world_uploaded) {
		int cells = PHYSICS_HAIR_WORLD_SDF_RES * PHYSICS_HAIR_WORLD_SDF_RES * PHYSICS_HAIR_WORLD_SDF_RES;
		gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_WORLD_SDF] * 4, h->world_sdf, (uint64_t)cells * 4 * sizeof(float));
		g->world_uploaded = 1;
	}

	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_ROOT] * 4, h->roots, (uint64_t)h->strand_count * 16 * sizeof(float));

	int rigid_count = physics_collect_rigid_bodies(g->body_rows, g->bodies, PHYSICS_HAIR_MAX_BODIES);
	int has_dyn     = 0;
	if (!writeback) {
		for (int i = 0; i < rigid_count; i++) {
			g->body_rows[i * 20 + 15] = -1.0f;
			g->bodies[i]              = NULL;
		}
	}
	else {
		for (int i = 0; i < rigid_count; i++) {
			if (g->bodies[i] != NULL) {
				has_dyn = 1;
				break;
			}
		}
	}
	int body_count = rigid_count;
	for (int i = 0; i < h->extra_count && body_count < PHYSICS_HAIR_MAX_BODIES; i++) {
		const float *e = &h->extra_spheres[i * 7];
		float       *r = &g->body_rows[body_count * 20];
		memset(r, 0, sizeof(float) * 20);
		r[0] = e[0];
		r[1] = e[1];
		r[2] = e[2];
		r[4] = r[5] = r[6]    = e[3];
		r[11]                 = 1.0f;
		r[12]                 = e[4];
		r[13]                 = e[5];
		r[14]                 = e[6];
		r[15]                 = -1.0f;
		g->bodies[body_count] = NULL;
		body_count++;
	}
	if (body_count > 0) {
		gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_BODIES] * 4, g->body_rows, (uint64_t)body_count * 20 * sizeof(float));
	}
	if (has_dyn) {
		memset(g->bacc, 0, (size_t)rigid_count * 6 * sizeof(int32_t));
		gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_BACC] * 4, g->bacc, (uint64_t)rigid_count * 6 * sizeof(int32_t));
	}

	int field_count = physics_collect_fields(g->field_rows, PHYSICS_HAIR_MAX_FIELDS);
	if (field_count > 0) {
		gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_FIELDS] * 4, g->field_rows, (uint64_t)field_count * 8 * sizeof(float));
	}

	uint32_t         aux       = 0;
	physics_ocean_t *ocean     = physics_get_ocean();
	float            ocean0[4] = {0}, ocean1[4] = {0};
	if (ocean != NULL && ocean->disp != NULL && ocean->phys_res >= 2 && ocean->phys_res <= HAIR_OCEAN_MAX) {
		int on = ocean->phys_res * ocean->phys_res;
		gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_OCEAN] * 4, ocean->disp, (uint64_t)on * 4 * sizeof(float));
		ocean0[0] = ocean->min_x;
		ocean0[1] = ocean->min_y;
		ocean0[2] = 1.0f / fmaxf(ocean->size_x, 1e-4f);
		ocean0[3] = 1.0f / fmaxf(ocean->size_y, 1e-4f);
		ocean1[0] = ocean->base_z;
		ocean1[1] = ocean->buoyancy;
		ocean1[2] = (float)ocean->phys_res;
		aux |= 1u;
	}

	if (grid != NULL) {
		bool any_ext = false;
		for (int i = 0; i < h->total_verts; i++) {
			vec4_t p   = {h->pos[i * 3], h->pos[i * 3 + 1], h->pos[i * 3 + 2], 1.0f};
			vec4_t u   = {0};
			float  wet = 0.0f;
			if (physics_sim_sample(grid, p, &u, &wet)) {
				float speed2           = u.x * u.x + u.y * u.y + u.z * u.z;
				float coupling         = wet > 0.001f ? wet : (speed2 > 1e-4f ? 0.35f : 0.0f);
				g->ext_rows[i * 4 + 0] = u.x;
				g->ext_rows[i * 4 + 1] = u.y;
				g->ext_rows[i * 4 + 2] = u.z;
				g->ext_rows[i * 4 + 3] = coupling;
				if (coupling > 0.0f)
					any_ext = true;
			}
			else {
				memset(&g->ext_rows[i * 4], 0, sizeof(float) * 4);
			}
		}
		if (any_ext) {
			gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_EXT] * 4, g->ext_rows, (uint64_t)h->total_verts * 4 * sizeof(float));
			aux |= 2u;
		}
	}

	float hgrid0[4] = {0};
	if (h->volume > 0.001f) {
		hair_fill_hgrid0(mn, mx, h->max_len, hgrid0);
		aux |= 4u;
	}

	vec4_t grav = physics_get_gravity();
	float  sdt  = dt / (float)HAIR_SUBSTEPS;
	mat4_t inv  = h->scalp_inv_world;
	*k          = (hair_gpu_const_t){
	    .counts  = {(uint32_t)h->strand_count, (uint32_t)h->verts_per_strand, (uint32_t)body_count, (uint32_t)field_count},
	    .flags   = {HAIR_SUBSTEPS, (uint32_t)h->has_scalp_sdf, (uint32_t)h->has_world_sdf, aux},
	    .sdims   = {PHYSICS_HAIR_SDF_RES, PHYSICS_HAIR_WORLD_SDF_RES, HAIR_HGRID_RES, 0},
	    .grav    = {grav.x, grav.y, grav.z, sdt},
	    .params  = {h->stiffness, h->damping, h->friction, h->thickness},
	    .params2 = {h->volume, h->sim_time, h->mass, h->drag},
	    .params3 = {h->adhesion, 0.0f, 0.0f, 0.0f},
	    .scalp0  = {h->scalp_min[0], h->scalp_min[1], h->scalp_min[2], h->scalp_inv_cell},
	    .world0  = {h->world_min[0], h->world_min[1], h->world_min[2], h->world_inv_cell},
	    .ocean0  = {ocean0[0], ocean0[1], ocean0[2], ocean0[3]},
	    .ocean1  = {ocean1[0], ocean1[1], ocean1[2], ocean1[3]},
	    .hgrid0  = {hgrid0[0], hgrid0[1], hgrid0[2], hgrid0[3]},
	    .sinv0   = {inv.m[0], inv.m[4], inv.m[8], inv.m[12]},
	    .sinv1   = {inv.m[1], inv.m[5], inv.m[9], inv.m[13]},
	    .sinv2   = {inv.m[2], inv.m[6], inv.m[10], inv.m[14]},
	};
	if (out_rigid_count != NULL)
		*out_rigid_count = rigid_count;
	if (out_has_dyn != NULL)
		*out_has_dyn = has_dyn;
	return true;
}

static void hair_dispatch_substeps(physics_hair_t *h, hair_gpu_const_t *k, float dt) {
	float sdt         = dt / (float)HAIR_SUBSTEPS;
	int   hgrid_cells = HAIR_HGRID_RES * HAIR_HGRID_RES * HAIR_HGRID_RES;
	for (int sub = 0; sub < HAIR_SUBSTEPS; sub++) {
		k->params2[1] = h->sim_time + sdt * (float)sub;
		if (h->has_scalp_prev) {
			float  alpha = (float)(sub + 1) / (float)HAIR_SUBSTEPS;
			mat4_t sub_i = mat4_inv(mat4_tween(h->scalp_prev_world, h->scalp_world, alpha));
			k->sinv0[0]  = sub_i.m[0];
			k->sinv0[1]  = sub_i.m[4];
			k->sinv0[2]  = sub_i.m[8];
			k->sinv0[3]  = sub_i.m[12];
			k->sinv1[0]  = sub_i.m[1];
			k->sinv1[1]  = sub_i.m[5];
			k->sinv1[2]  = sub_i.m[9];
			k->sinv1[3]  = sub_i.m[13];
			k->sinv2[0]  = sub_i.m[2];
			k->sinv2[1]  = sub_i.m[6];
			k->sinv2[2]  = sub_i.m[10];
			k->sinv2[3]  = sub_i.m[14];
		}
		if (k->flags[3] & 4u) {
			hair_gpu_run(h, k, HAIR_K_HGRID_CLEAR, hgrid_cells, sub);
			hair_gpu_run(h, k, HAIR_K_HGRID_SPLAT, h->total_verts, sub);
		}
		hair_gpu_run(h, k, HAIR_K_STEP, h->strand_count, sub);
	}
	h->sim_time += dt;
}

void physics_hair_step(physics_hair_t *h, float dt, physics_sim_t *grid) {
	if (h == NULL || dt <= 0.0f || h->failed) {
		return;
	}
	hair_gpu_const_t k;
	int              rigid_count = 0, has_dyn = 0;
	if (!hair_prepare_frame(h, dt, grid, 1, &k, &rigid_count, &has_dyn)) {
		return;
	}
	hair_dispatch_substeps(h, &k, dt);

	hair_gpu_t *g = h->gpu;
	gpu_storage_read(g->buffer, (uint64_t)g->slots[HAIR_S_POS] * 4, h->pos, (uint64_t)h->total_verts * 3 * sizeof(float));
	if (grid != NULL) {
		gpu_storage_read(g->buffer, (uint64_t)g->slots[HAIR_S_VEL] * 4, h->vel, (uint64_t)h->total_verts * 3 * sizeof(float));
	}
	if (has_dyn) {
		gpu_storage_read(g->buffer, (uint64_t)g->slots[HAIR_S_BACC] * 4, g->bacc, (uint64_t)rigid_count * 6 * sizeof(int32_t));
		float inv_acc = 1.0f / (HAIR_ACC_SCALE * (float)HAIR_SUBSTEPS);
		for (int i = 0; i < rigid_count; i++) {
			if (g->bodies[i] == NULL) {
				continue;
			}
			int32_t *v = &g->bacc[i * 6];
			if ((v[0] | v[1] | v[2] | v[3] | v[4] | v[5]) == 0) {
				continue;
			}
			vec4_t c;
			physics_body_get_pos(g->bodies[i], &c);
			vec4_t imp = {v[0] * inv_acc, v[1] * inv_acc, v[2] * inv_acc, 0.0f};
			vec4_t tq  = {v[3] * inv_acc, v[4] * inv_acc, v[5] * inv_acc, 0.0f};
			hair_push_body(g->bodies[i], c, imp, tq);
		}
	}
}

// Pre-simulates hair at static frame-0 roots until settled, then zeroes velocity for a clean frame-0 rest pose
void physics_hair_settle(physics_hair_t *h, float dt, int max_frames) {
	if (h == NULL || h->failed || max_frames <= 0) {
		return;
	}
	float step_dt = dt > 1e-4f ? dt : (1.0f / 24.0f);
	if (step_dt > 1.0f / 24.0f)
		step_dt = 1.0f / 24.0f;
	else if (step_dt < 1.0f / 60.0f)
		step_dt = 1.0f / 60.0f;

	float orig_damping  = h->damping;
	float orig_friction = h->friction;
	int   orig_has_prev = h->has_scalp_prev;
	h->has_scalp_prev   = 0;
	if (h->damping < 0.35f) {
		h->damping = 0.35f;
	}

	// Upload static frame-0 roots/colliders/fields/ocean once so all settle frames batch on the GPU without per-frame flushes
	hair_gpu_const_t k;
	if (!hair_prepare_frame(h, step_dt, NULL, 0, &k, NULL, NULL)) {
		h->damping        = orig_damping;
		h->friction       = orig_friction;
		h->has_scalp_prev = orig_has_prev;
		return;
	}
	k.params3[0]           = 0.0f;
	hair_gpu_t *g          = h->gpu;
	int         segs       = h->verts_per_strand;
	int         free_verts = h->strand_count * (segs - 1);
	int         ramp_start = max_frames > 32 ? max_frames - 32 : max_frames / 2;

	for (int f = 0; f < max_frames; f++) {
		if (f < ramp_start) {
			k.params[2] = orig_friction * 0.1f;
		}
		else {
			float rt    = (float)(f - ramp_start) / (float)(max_frames - ramp_start > 0 ? max_frames - ramp_start : 1);
			k.params[2] = orig_friction * (0.1f + 0.9f * rt);
		}
		hair_dispatch_substeps(h, &k, step_dt);

		if (((f + 1) % 8 == 0) && (f + 1 < max_frames) && f >= 15 && free_verts > 0) {
			gpu_storage_read(g->buffer, (uint64_t)g->slots[HAIR_S_VEL] * 4, h->vel, (uint64_t)h->total_verts * 3 * sizeof(float));
			float sum_v = 0.0f, max_v = 0.0f;
			for (int s = 0; s < h->strand_count; s++) {
				for (int j = 1; j < segs; j++) {
					int   vi = (s * segs + j) * 3;
					float vl = sqrtf(h->vel[vi] * h->vel[vi] + h->vel[vi + 1] * h->vel[vi + 1] + h->vel[vi + 2] * h->vel[vi + 2]);
					sum_v += vl;
					if (vl > max_v)
						max_v = vl;
				}
			}
			if (sum_v / (float)free_verts < 0.003f && max_v < 0.10f) {
				break;
			}
		}
	}

	uint64_t tv = (uint64_t)h->total_verts;
	gpu_storage_read(g->buffer, (uint64_t)g->slots[HAIR_S_POS] * 4, h->pos, tv * 3 * sizeof(float));
	memset(h->vel, 0, (size_t)tv * 3 * sizeof(float));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_PREV] * 4, h->pos, tv * 3 * sizeof(float));
	gpu_storage_write(g->buffer, (uint64_t)g->slots[HAIR_S_VEL] * 4, h->vel, tv * 3 * sizeof(float));

	h->damping        = orig_damping;
	h->friction       = orig_friction;
	h->has_scalp_prev = orig_has_prev;
	h->sim_time       = 0.0f;
}

#endif
