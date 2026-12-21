#include "../global.h"

#define FRACTURE_K       12 // Max spheres per chunk
#define FRACTURE_K_SOLID 8  // Spheres per solid structural chunk
#define FRACTURE_SUB     4
#define FRACTURE_BS      16      // pos 3, quat 4, vel 3, angvel 3, released, sleeping, still steps
#define FRACTURE_PS      8       // pos 3, quat 4, visible/released
#define FRACTURE_DENSITY 2400.0f // Concrete density kg/m^3
#define FRACTURE_SOAK    2.0f
#define FRACTURE_WALL    0.45f // Max shell thickness relative to the wall

#define FRACTURE_MODE_SOLID 0
#define FRACTURE_MODE_SHELL 1

#define FRACTURE_COLLAPSE_BOTTOM 0
#define FRACTURE_COLLAPSE_TOP    1
#define FRACTURE_COLLAPSE_RADIAL 2
#define FRACTURE_COLLAPSE_IMPACT 3

typedef struct mesh_fracture {
	i32  np;      // Total bodies (np_main + np_debris)
	i32  np_main; // Main fractured chunks
	i32  nt;      // Original input triangle count (for cache validation)
	i32  nv;      // Original input vertex count (for cache validation)
	i32  mode;
	i32  collapse;
	f32  seed;
	f32  blast;
	f32  spin;
	f32  start;
	f32  spread;
	f32  shrink;
	f32  roughness;
	f32  debris;
	f32  shift;
	f32  dir;
	f32  mcx; // Center xy
	f32  mcy;
	f32  bmin[3];
	f32  bmax[3];
	f32  drop_z;
	f32  drop_vz;
	f32  lean_ang;
	f32  lean_ax[2]; // Horizontal tilt axis
	f32 *st;
	i32 *pid; // Shell mode: triangle -> chunk
	f32 *t0;  // Release frame
	f32 *pc;  // Rest centers xyz, weight/volume
	f32 *lp;  // Spheres, chunk space (np * FRACTURE_K * 3)
	u8  *sk;  // Sphere count per chunk (1..FRACTURE_K)
	f32 *lg;  // Ground points, chunk space
	i32 *gs;  // First ground point per chunk (length np + 1)
	f32 *rp;  // Sphere radius
	f32 *rad; // Bounding radius
	f32 *im;  // Inverse mass
	f32 *ii;  // Inverse inertia
	f32 *th;  // Shell mode: thickness per vertex

	// Solid mode: pre-built chunk geometry in chunk-local space
	i32 *cv_start;  // First vertex per chunk (length np + 1)
	i32 *ci_start;  // First index per chunk (length np + 1)
	f32 *cpos;      // Chunk-local positions
	f32 *cnor;      // Chunk-local normals
	f32 *ctex;      // Chunk UVs
	u32 *cind;      // Local indices (0..vcount-1 within each chunk)
	i32 *dparent;   // For debris chunks (>= np_main): parent main chunk index
	f32 *doff;      // For debris chunks: offset from parent center in parent space
	f32 *crack_dir; // Per-chunk deterministic pre-crack sag/tilt vector (np_main * 6)

	// Impact state (for Collapse = Impact or moving-collider breakoff)
	bool has_impact;
	f32  imp_pos[3];
	f32  imp_vel[3];

	// GPU compute physics state (base/shaders/compute/gpu_fracture.shader)
	void *gpu_buf;
	u32   gpu_slots[16];
	f32   gpu_inv_cell;
	f32   gpu_ground_z;
	f32   gpu_ground_n[3];
	bool  gpu_has_ground;
} mesh_fracture_t;

static f32 fracture_input(ui_node_t *node, i32 idx, f32 def) {
	return idx < node->inputs->length ? nodes_mesh_value(node, idx) : def;
}

static i32 fracture_button(ui_node_t *node, i32 idx, i32 def) {
	return idx < node->buttons->length ? nodes_mesh_button(node, idx) : def;
}

static f32 fracture_rnd(mesh_fracture_t *fr, f32 n) {
	f32 x = sinf(n * 12.9898f + fr->seed * 78.233f) * 43758.5453f;
	return x - floorf(x);
}

static f32 fracture_hash3(i32 x, i32 y, i32 z, i32 seed) {
	u32 h = (u32)(x * 374761393 + y * 668265263 + z * 2147483647 + seed * 1274126177);
	h     = (h ^ (h >> 13)) * 1274126177u;
	h     = h ^ (h >> 16);
	return (f32)(h & 0x00ffffffu) / 16777216.0f * 2.0f - 1.0f;
}

static f32 fracture_noise3(f32 x, f32 y, f32 z, i32 seed) {
	i32 ix = (i32)floorf(x), iy = (i32)floorf(y), iz = (i32)floorf(z);
	f32 fx = x - ix, fy = y - iy, fz = z - iz;
	f32 ux   = fx * fx * (3.0f - 2.0f * fx);
	f32 uy   = fy * fy * (3.0f - 2.0f * fy);
	f32 uz   = fz * fz * (3.0f - 2.0f * fz);
	f32 c000 = fracture_hash3(ix, iy, iz, seed);
	f32 c100 = fracture_hash3(ix + 1, iy, iz, seed);
	f32 c010 = fracture_hash3(ix, iy + 1, iz, seed);
	f32 c110 = fracture_hash3(ix + 1, iy + 1, iz, seed);
	f32 c001 = fracture_hash3(ix, iy, iz + 1, seed);
	f32 c101 = fracture_hash3(ix + 1, iy, iz + 1, seed);
	f32 c011 = fracture_hash3(ix, iy + 1, iz + 1, seed);
	f32 c111 = fracture_hash3(ix + 1, iy + 1, iz + 1, seed);
	f32 x00  = c000 + (c100 - c000) * ux;
	f32 x10  = c010 + (c110 - c010) * ux;
	f32 x01  = c001 + (c101 - c001) * ux;
	f32 x11  = c011 + (c111 - c011) * ux;
	f32 y0   = x00 + (x10 - x00) * uy;
	f32 y1   = x01 + (x11 - x01) * uy;
	return y0 + (y1 - y0) * uz;
}

// Smoothly invertible 3D fracture warp W(p) for jagged concrete cracks (3-octave craggy noise)
typedef struct {
	f32  freq1;
	f32  amp1;
	f32  freq2;
	f32  amp2;
	f32  freq3;
	f32  amp3;
	i32  seed;
	bool active;
} fracture_warp_t;

static void fracture_warp_eval(const fracture_warp_t *w, const f32 p[3], f32 out[3]) {
	if (!w->active) {
		out[0] = out[1] = out[2] = 0.0f;
		return;
	}
	f32 x1 = p[0] * w->freq1, y1 = p[1] * w->freq1, z1 = p[2] * w->freq1;
	f32 x2 = p[0] * w->freq2, y2 = p[1] * w->freq2, z2 = p[2] * w->freq2;
	f32 x3 = p[0] * w->freq3, y3 = p[1] * w->freq3, z3 = p[2] * w->freq3;
	out[0] = fracture_noise3(x1, y1, z1, w->seed + 11) * w->amp1 + fracture_noise3(x2, y2, z2, w->seed + 101) * w->amp2 +
	         fracture_noise3(x3, y3, z3, w->seed + 211) * w->amp3;
	out[1] = fracture_noise3(x1, y1, z1, w->seed + 37) * w->amp1 + fracture_noise3(x2, y2, z2, w->seed + 137) * w->amp2 +
	         fracture_noise3(x3, y3, z3, w->seed + 241) * w->amp3;
	out[2] = fracture_noise3(x1, y1, z1, w->seed + 73) * w->amp1 + fracture_noise3(x2, y2, z2, w->seed + 173) * w->amp2 +
	         fracture_noise3(x3, y3, z3, w->seed + 277) * w->amp3;
}

static void fracture_warp_fwd(const fracture_warp_t *w, const f32 p[3], f32 q[3]) {
	f32 d[3];
	fracture_warp_eval(w, p, d);
	q[0] = p[0] + d[0];
	q[1] = p[1] + d[1];
	q[2] = p[2] + d[2];
}

static void fracture_warp_inv(const fracture_warp_t *w, const f32 q[3], f32 p[3]) {
	p[0] = q[0];
	p[1] = q[1];
	p[2] = q[2];
	if (!w->active) {
		return;
	}
	f32 d[3];
	for (i32 it = 0; it < 6; it++) {
		fracture_warp_eval(w, p, d);
		p[0] = q[0] - d[0];
		p[1] = q[1] - d[1];
		p[2] = q[2] - d[2];
	}
}

// q is x, y, z, w
static void fracture_qrot(const f32 *q, f32 vx, f32 vy, f32 vz, f32 *o) {
	f32 tx = 2.0f * (q[1] * vz - q[2] * vy);
	f32 ty = 2.0f * (q[2] * vx - q[0] * vz);
	f32 tz = 2.0f * (q[0] * vy - q[1] * vx);
	o[0]   = vx + q[3] * tx + (q[1] * tz - q[2] * ty);
	o[1]   = vy + q[3] * ty + (q[2] * tx - q[0] * tz);
	o[2]   = vz + q[3] * tz + (q[0] * ty - q[1] * tx);
}

static void fracture_qmul(const f32 *a, const f32 *b, f32 *o) {
	f32 x = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
	f32 y = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
	f32 z = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
	f32 w = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
	o[0]  = x;
	o[1]  = y;
	o[2]  = z;
	o[3]  = w;
}

static void fracture_qaxis(f32 ax, f32 ay, f32 az, f32 ang, f32 *q) {
	f32 h = 0.5f * ang;
	f32 s = sinf(h);
	q[0]  = ax * s;
	q[1]  = ay * s;
	q[2]  = az * s;
	q[3]  = cosf(h);
}

static bool fracture_dynamic(mesh_fracture_t *fr, i32 b) {
	return fr->st[b * FRACTURE_BS + 13] > 0.5f && fr->st[b * FRACTURE_BS + 14] < 0.5f;
}

static void fracture_sphere_world(mesh_fracture_t *fr, i32 b, i32 i, f32 *o) {
	f32 *s = fr->st + b * FRACTURE_BS;
	f32 *l = fr->lp + (b * FRACTURE_K + i) * 3;
	fracture_qrot(s + 3, l[0], l[1], l[2], o);
	o[0] += s[0];
	o[1] += s[1];
	o[2] += s[2];
}

// Breaks chunk p off
static void fracture_release(mesh_fracture_t *fr, i32 p) {
	f32 *st    = fr->st;
	f32 *s     = st + p * FRACTURE_BS;
	f32  sh    = fmaxf(fr->shift, 0.0f);
	f32  s01   = fminf(sh, 1.0f);
	f32  dir_x = fr->lean_ax[1];
	f32  dir_y = -fr->lean_ax[0];
	s[13]      = 1.0f;

	// Debris spawns at its parent's current world pose + offset (hugging the crushing exterior seam!)
	bool is_debris = p >= fr->np_main;
	if (is_debris && fr->dparent != NULL) {
		i32  par = fr->dparent[p - fr->np_main];
		f32 *ps  = st + par * FRACTURE_BS;
		f32 *off = fr->doff + (p - fr->np_main) * 3;
		f32  wo[3];
		fracture_qrot(ps + 3, off[0], off[1], off[2], wo);
		s[0]    = ps[0] + wo[0];
		s[1]    = ps[1] + wo[1];
		s[2]    = ps[2] + wo[2];
		f32 pox = s[0] - fr->mcx, poy = s[1] - fr->mcy;
		f32 pol = fmaxf(sqrtf(pox * pox + poy * poy), 0.001f);
		f32 dox = (pox / pol) * (1.0f - s01) + dir_x * s01;
		f32 doy = (poy / pol) * (1.0f - s01) + dir_y * s01;
		s[0] += dox * fr->rad[p] * 0.65f;
		s[1] += doy * fr->rad[p] * 0.65f;
		if (s[2] < fr->bmin[2] + fr->rad[p]) {
			s[2] = fr->bmin[2] + fr->rad[p];
		}
		f32 a0 = fracture_rnd(fr, p * 4.1f + 1.0f) * 6.28318f;
		f32 a1 = fracture_rnd(fr, p * 7.3f + 2.0f) * 3.14159f;
		f32 a2 = fracture_rnd(fr, p * 2.9f + 3.0f) * 6.28318f;
		f32 q1[4], q2[4];
		fracture_qaxis(0.0f, 0.0f, 1.0f, a0, q1);
		fracture_qaxis(cosf(a2), sinf(a2), 0.0f, a1, q2);
		fracture_qmul(q1, q2, s + 3);
		s[7] = ps[7];
		s[8] = ps[8];
		s[9] = ps[9];
	}

	f32 ox = s[0] - fr->mcx, oy = s[1] - fr->mcy;
	f32 ol = fmaxf(sqrtf(ox * ox + oy * oy), 0.0001f);
	f32 hz = fmaxf(fr->bmax[2] - fr->bmin[2], 0.01f);
	f32 zn = fminf(fmaxf((s[2] - fr->bmin[2]) / hz, 0.0f), 1.0f);
	if (fr->has_impact && fr->collapse == FRACTURE_COLLAPSE_IMPACT) {
		f32 dx     = s[0] - fr->imp_pos[0];
		f32 dy     = s[1] - fr->imp_pos[1];
		f32 dz     = s[2] - fr->imp_pos[2];
		f32 dist   = sqrtf(dx * dx + dy * dy + dz * dz);
		f32 hx_sz  = fr->bmax[0] - fr->bmin[0];
		f32 hy_sz  = fr->bmax[1] - fr->bmin[1];
		f32 obj_sz = fmaxf(fmaxf(hx_sz, hy_sz), fmaxf(hz, 0.1f));
		f32 prox   = 1.0f / (1.0f + (dist / obj_sz) * 2.2f);
		f32 spd    = sqrtf(fr->imp_vel[0] * fr->imp_vel[0] + fr->imp_vel[1] * fr->imp_vel[1] + fr->imp_vel[2] * fr->imp_vel[2]);
		f32 ivx    = spd > 0.001f ? fr->imp_vel[0] / spd : ox / ol;
		f32 ivy    = spd > 0.001f ? fr->imp_vel[1] / spd : oy / ol;
		f32 ivz    = spd > 0.001f ? fr->imp_vel[2] / spd : 0.0f;
		f32 rx     = dist > 0.01f ? dx / dist : ox / ol;
		f32 ry     = dist > 0.01f ? dy / dist : oy / ol;
		f32 rz     = dist > 0.01f ? dz / dist : 0.3f;
		f32 r_dot  = rx * ivx + ry * ivy + rz * ivz;
		if (r_dot < 0.0f) {
			rx -= ivx * r_dot * 0.85f;
			ry -= ivy * r_dot * 0.85f;
			rz -= ivz * r_dot * 0.85f;
		}
		f32 hf   = zn < 0.14f ? (0.20f + 0.80f * (zn / 0.14f)) : 1.0f;
		f32 cspd = fminf(spd, 14.0f);
		f32 fwd  = cspd * (0.10f + 0.45f * prox) * hf;
		f32 out  = (fr->blast * (0.30f + 0.80f * prox) + cspd * 0.14f * prox) * hf;
		if (is_debris) {
			out *= 1.15f;
		}
		f32 jamp = (0.18f + 0.35f * fr->blast) * hf;
		s[7]     = ivx * fwd + rx * out + (fracture_rnd(fr, p * 2.13f + 4.0f) - 0.5f) * jamp;
		s[8]     = ivy * fwd + ry * out + (fracture_rnd(fr, p * 4.71f + 5.0f) - 0.5f) * jamp;
		s[9]     = ivz * fwd + rz * out + (0.18f + 0.40f * prox) * fmaxf(fr->blast, 0.5f) * hf + (fracture_rnd(fr, p * 9.13f + 6.0f) - 0.5f) * jamp * 0.6f;

		f32 sp = (fr->spin + cspd * 0.35f * prox) * (0.6f + 1.6f * fracture_rnd(fr, p * 3.3f + 10.0f)) * hf;
		if (is_debris) {
			sp *= 2.0f;
		}
		f32 cx = dy * ivz - dz * ivy;
		f32 cy = dz * ivx - dx * ivz;
		f32 cz = dx * ivy - dy * ivx;
		f32 cl = fmaxf(sqrtf(cx * cx + cy * cy + cz * cz), 0.01f);
		s[10]  = (cx / cl) * sp * 0.6f + (fracture_rnd(fr, p * 6.1f + 7.0f) - 0.5f) * sp;
		s[11]  = (cy / cl) * sp * 0.6f + (fracture_rnd(fr, p * 8.3f + 8.0f) - 0.5f) * sp;
		s[12]  = (cz / cl) * sp * 0.6f + (fracture_rnd(fr, p * 1.9f + 9.0f) - 0.5f) * sp;
		return;
	}
	f32 bs = fr->blast * (0.35f + 0.75f * fracture_rnd(fr, p * 7.77f + 3.0f));
	if (is_debris) {
		bs = fr->blast * (0.28f + 0.95f * fracture_rnd(fr, p * 3.71f + 1.0f));
	}
	f32 rx      = (ox / ol) * (1.0f - s01) + dir_x * s01;
	f32 ry      = (oy / ol) * (1.0f - s01) + dir_y * s01;
	f32 shift_v = sh * sqrtf(hz) * (0.35f + 0.85f * zn) * (0.75f + 0.5f * fracture_rnd(fr, p * 4.91f + 13.0f));
	if (fr->mode == FRACTURE_MODE_SOLID && fr->collapse == FRACTURE_COLLAPSE_BOTTOM) {
		f32 vx_in = s[7], vy_in = s[8], vz_in = s[9];
		s[7] = vx_in + rx * bs + dir_x * shift_v + (fracture_rnd(fr, p * 2.13f + 4.0f) - 0.5f) * fr->blast * 0.42f;
		s[8] = vy_in + ry * bs + dir_y * shift_v + (fracture_rnd(fr, p * 4.71f + 5.0f) - 0.5f) * fr->blast * 0.42f;
		s[9] = vz_in + (is_debris ? fr->blast * (0.22f * fracture_rnd(fr, p * 9.13f + 6.0f) - 0.25f) : -fr->blast * 0.12f * fracture_rnd(fr, p * 9.13f + 6.0f));
	}
	else {
		s[7] = rx * bs + dir_x * shift_v + (fracture_rnd(fr, p * 2.13f + 4.0f) - 0.5f) * fr->blast * 0.5f;
		s[8] = ry * bs + dir_y * shift_v + (fracture_rnd(fr, p * 4.71f + 5.0f) - 0.5f) * fr->blast * 0.5f;
		s[9] = fr->blast * 0.5f * fracture_rnd(fr, p * 9.13f + 6.0f);
	}
	if (s01 > 0.0f) {
		f32 fwd = s[7] * dir_x + s[8] * dir_y;
		if (fwd < 0.0f) {
			s[7] -= dir_x * fwd * s01;
			s[8] -= dir_y * fwd * s01;
		}
	}
	f32 sp = fr->spin * (0.8f + 2.2f * fracture_rnd(fr, p * 3.3f + 10.0f));
	if (is_debris) {
		sp *= 2.4f;
	}
	f32 tx = (-oy / ol) * (1.0f - s01) + fr->lean_ax[0] * s01;
	f32 ty = (ox / ol) * (1.0f - s01) + fr->lean_ax[1] * s01;
	s[10]  = tx * sp * 0.38f + (fracture_rnd(fr, p * 6.1f + 7.0f) - 0.5f) * sp;
	s[11]  = ty * sp * 0.38f + (fracture_rnd(fr, p * 8.3f + 8.0f) - 0.5f) * sp;
	s[12]  = (fracture_rnd(fr, p * 1.9f + 9.0f) - 0.5f) * sp;
}

static void fracture_update_kinematic_upper(mesh_fracture_t *fr, i32 frame, f32 dt) {
	if (fr->mode != FRACTURE_MODE_SOLID || fr->collapse != FRACTURE_COLLAPSE_BOTTOM) {
		return;
	}
	if (frame < fr->start) {
		return;
	}
	f32    hz       = fmaxf(fr->bmax[2] - fr->bmin[2], 0.01f);
	f32    max_drop = hz * 0.58f; // Upper structure settles onto the rubble pile, never below floor
	vec4_t g        = physics_get_gravity();
	f32    gz       = fmaxf(-g.z, 1.0f);
	f32    elap     = (f32)(frame - fr->start);
	f32    prog     = fr->spread > 1.0f ? fminf(elap / fr->spread, 1.0f) : 1.0f;

	// Smoothly accelerate downward as lower columns fail, keeping upper floors seated directly on the crushing rubble front!
	max_drop        = hz * 0.68f;
	f32 target_drop = max_drop * (0.28f * prog + 0.72f * prog * prog);
	if (fr->drop_z < target_drop) {
		f32 accel = gz * 0.48f;
		fr->drop_vz += accel * dt;
		f32 vmax = hz * 0.55f;
		if (fr->drop_vz > vmax) {
			fr->drop_vz = vmax;
		}
		f32 next_z = fr->drop_z + fr->drop_vz * dt;
		if (next_z > target_drop) {
			fr->drop_vz = (target_drop - fr->drop_z) / fmaxf(dt, 1e-4f);
			next_z      = target_drop;
		}
		fr->drop_z = next_z;
	}
	else {
		fr->drop_vz *= 0.85f;
	}
	// Structural lean & horizontal shift as one side yields earlier (default ~4 degrees, stronger when Shift > 0)
	f32 sh        = fmaxf(fr->shift, 0.0f);
	f32 s01       = fminf(sh, 1.0f);
	f32 dir_x     = fr->lean_ax[1];
	f32 dir_y     = -fr->lean_ax[0];
	fr->lean_ang  = fminf((0.068f + 0.42f * sh) * prog * prog, 1.0f);
	f32 lat_shift = hz * 0.45f * sh * prog * prog;

	f32 qlean[4];
	fracture_qaxis(fr->lean_ax[0], fr->lean_ax[1], 0.0f, fr->lean_ang, qlean);
	f32 pivot[3] = {fr->mcx, fr->mcy, fr->bmin[2] + hz * (0.35f - 0.29f * s01)};

	for (i32 p = 0; p < fr->np_main; p++) {
		f32 *s = fr->st + p * FRACTURE_BS;
		if (s[13] > 0.5f) {
			continue; // Already released
		}
		// Rigid-body motion of the descending, leaning upper building
		f32 rx = fr->pc[p * 4] - pivot[0];
		f32 ry = fr->pc[p * 4 + 1] - pivot[1];
		f32 rz = fr->pc[p * 4 + 2] - pivot[2];
		f32 ro[3];
		fracture_qrot(qlean, rx, ry, rz, ro);

		// Progressive pre-crack opening: razor-tight hairline cracks far above, opening cleanly near the crush front!
		f32 crack_win = fmaxf(fr->spread * 0.38f, 22.0f);
		f32 pre       = fr->t0[p] - (f32)frame;
		f32 cfac      = 0.0f;
		if (pre < crack_win) {
			f32 u = fminf(fmaxf(1.0f - pre / crack_win, 0.0f), 1.0f);
			cfac  = u * u * u;
		}
		f32 *cd   = fr->crack_dir + p * 6;
		f32  csep = hz * 0.011f * cfac;
		f32  nx   = pivot[0] + ro[0] + dir_x * lat_shift + cd[0] * csep;
		f32  ny   = pivot[1] + ro[1] + dir_y * lat_shift + cd[1] * csep;
		f32  nz   = pivot[2] + ro[2] - fr->drop_z + cd[2] * csep;
		// Clamp above floor
		f32 minz = fr->bmin[2] + fr->rad[p] * 0.35f;
		if (nz < minz) {
			nz = minz;
		}
		if (dt > 1e-6f) {
			s[7] = (nx - s[0]) / dt;
			s[8] = (ny - s[1]) / dt;
			s[9] = (nz - s[2]) / dt;
		}
		s[0] = nx;
		s[1] = ny;
		s[2] = nz;

		// Combine lean + subtle per-chunk pre-crack tilt
		f32 qcrack[4];
		f32 cang = 0.042f * cfac;
		fracture_qaxis(cd[3], cd[4], cd[5], cang, qcrack);
		fracture_qmul(qcrack, qlean, s + 3);
	}
}

static void fracture_qrot_inv(const f32 *q, f32 vx, f32 vy, f32 vz, f32 *o) {
	f32 iq[4] = {-q[0], -q[1], -q[2], q[3]};
	fracture_qrot(iq, vx, vy, vz, o);
}

static bool fracture_sphere_hits_rb(const f32 *r, const f32 bpos[3], const f32 sp[3], f32 sr) {
	f32 btype = r[3];
	f32 hx = r[4], hy = r[5], hz = r[6];
	f32 dx = sp[0] - bpos[0], dy = sp[1] - bpos[1], dz = sp[2] - bpos[2];
	if (btype < 0.5f) {
		f32 rr = hx + sr;
		return dx * dx + dy * dy + dz * dz <= rr * rr;
	}
	f32 rr = sqrtf(hx * hx + hy * hy + hz * hz) + sr;
	if (dx * dx + dy * dy + dz * dz > rr * rr) {
		return false;
	}
	f32 loc[3];
	fracture_qrot_inv(r + 8, dx, dy, dz, loc);
	f32 cx = fmaxf(-hx, fminf(loc[0], hx));
	f32 cy = fmaxf(-hy, fminf(loc[1], hy));
	f32 cz = fmaxf(-hz, fminf(loc[2], hz));
	f32 ex = loc[0] - cx, ey = loc[1] - cy, ez = loc[2] - cz;
	return ex * ex + ey * ey + ez * ez <= sr * sr;
}

// Swept rigid-body impact detection, chunk breakoff, shockwave scheduling, and dynamic body drag
static void fracture_apply_impacts(mesh_fracture_t *fr, i32 frame, f32 dt, const f32 *body_rows, void **body_ptrs, i32 body_count) {
	if (body_count <= 0) {
		return;
	}
	f32 pa[3];
	for (i32 bi = 0; bi < body_count; bi++) {
		const f32 *r  = body_rows + bi * 20;
		f32        vx = r[12], vy = r[13], vz = r[14];
		f32        spd = sqrtf(vx * vx + vy * vy + vz * vz);
		if (spd < 0.4f) {
			continue;
		}
		f32 p1[3] = {r[0], r[1], r[2]};
		f32 p0[3] = {p1[0] - vx * dt, p1[1] - vy * dt, p1[2] - vz * dt};
		f32 dx_s = p1[0] - p0[0], dy_s = p1[1] - p0[1], dz_s = p1[2] - p0[2];
		f32 seg2 = dx_s * dx_s + dy_s * dy_s + dz_s * dz_s;
		f32 brad = r[3] < 0.5f ? r[4] : sqrtf(r[4] * r[4] + r[5] * r[5] + r[6] * r[6]);

		bool hit_any    = false;
		i32  hit_chunks = 0;
		f32  hit_pos[3] = {0.0f, 0.0f, 0.0f};
		f32  best_t     = 2.0f;

		for (i32 p = 0; p < fr->np_main; p++) {
			f32 *s = fr->st + p * FRACTURE_BS;
			if (s[13] > 0.5f) {
				continue;
			}
			// Broadphase closest point on [p0, p1] to chunk center
			f32 t = 1.0f;
			if (seg2 > 1e-10f) {
				t = ((s[0] - p0[0]) * dx_s + (s[1] - p0[1]) * dy_s + (s[2] - p0[2]) * dz_s) / seg2;
				t = fminf(fmaxf(t, 0.0f), 1.0f);
			}
			f32 qx = p0[0] + dx_s * t, qy = p0[1] + dy_s * t, qz = p0[2] + dz_s * t;
			f32 cdx = s[0] - qx, cdy = s[1] - qy, cdz = s[2] - qz;
			f32 crr = fr->rad[p] + brad + 0.03f;
			if (cdx * cdx + cdy * cdy + cdz * cdz > crr * crr) {
				continue;
			}

			// Fine test against chunk collision spheres along swept collider path
			bool hit_p   = false;
			f32  hit_t   = 1.0f;
			f32  hp_p[3] = {s[0], s[1], s[2]};
			i32  skp     = fr->sk[p];
			f32  sr      = fr->rp[p] + 0.02f;
			for (i32 i = 0; i < skp; i++) {
				fracture_sphere_world(fr, p, i, pa);
				f32 ts = 1.0f;
				if (seg2 > 1e-10f) {
					ts = ((pa[0] - p0[0]) * dx_s + (pa[1] - p0[1]) * dy_s + (pa[2] - p0[2]) * dz_s) / seg2;
					ts = fminf(fmaxf(ts, 0.0f), 1.0f);
				}
				f32 bp[3] = {p0[0] + dx_s * ts, p0[1] + dy_s * ts, p0[2] + dz_s * ts};
				if (fracture_sphere_hits_rb(r, bp, pa, sr)) {
					if (!hit_p || ts < hit_t) {
						hit_p   = true;
						hit_t   = ts;
						hp_p[0] = bp[0];
						hp_p[1] = bp[1];
						hp_p[2] = bp[2];
					}
				}
			}
			if (!hit_p) {
				continue;
			}
			if (!hit_any || hit_t < best_t) {
				best_t     = hit_t;
				hit_pos[0] = hp_p[0];
				hit_pos[1] = hp_p[1];
				hit_pos[2] = hp_p[2];
			}
			hit_any = true;
			hit_chunks++;

			fr->has_impact = true;
			fr->imp_pos[0] = hit_pos[0];
			fr->imp_pos[1] = hit_pos[1];
			fr->imp_pos[2] = hit_pos[2];
			fr->imp_vel[0] = vx;
			fr->imp_vel[1] = vy;
			fr->imp_vel[2] = vz;
			fracture_release(fr, p);
			// Transfer direct impact momentum to the struck chunk
			s[7] += vx * 0.35f;
			s[8] += vy * 0.35f;
			s[9] += vz * 0.35f;
		}

		if (hit_any) {
			fr->has_impact = true;
			fr->imp_pos[0] = hit_pos[0];
			fr->imp_pos[1] = hit_pos[1];
			fr->imp_pos[2] = hit_pos[2];
			fr->imp_vel[0] = vx;
			fr->imp_vel[1] = vy;
			fr->imp_vel[2] = vz;

			if (fr->collapse == FRACTURE_COLLAPSE_IMPACT) {
				f32 max_d = 0.05f;
				for (i32 p = 0; p < fr->np_main; p++) {
					f32 *s  = fr->st + p * FRACTURE_BS;
					f32  dx = s[0] - hit_pos[0], dy = s[1] - hit_pos[1], dz = s[2] - hit_pos[2];
					f32  d = sqrtf(dx * dx + dy * dy + dz * dz);
					if (d > max_d) {
						max_d = d;
					}
				}
				for (i32 p = 0; p < fr->np_main; p++) {
					f32 *s = fr->st + p * FRACTURE_BS;
					if (s[13] > 0.5f) {
						continue;
					}
					f32 dx = s[0] - hit_pos[0], dy = s[1] - hit_pos[1], dz = s[2] - hit_pos[2];
					f32 u     = sqrtf(dx * dx + dy * dy + dz * dz) / max_d;
					f32 wave  = fr->spread > 0.0f ? fr->spread * (0.85f * u + 0.15f * fracture_rnd(fr, p * 5.31f + 2.0f)) : 0.0f;
					f32 t_rel = (f32)frame + wave;
					if (t_rel < fr->t0[p]) {
						fr->t0[p] = t_rel;
					}
				}
				if (fr->dparent != NULL) {
					for (i32 p = fr->np_main; p < fr->np; p++) {
						i32 par = fr->dparent[p - fr->np_main];
						f32 tr  = fr->st[par * FRACTURE_BS + 13] > 0.5f ? (f32)frame : fr->t0[par];
						if (tr < fr->t0[p]) {
							fr->t0[p] = tr;
						}
					}
				}
			}
			else if (fr->dparent != NULL) {
				for (i32 p = fr->np_main; p < fr->np; p++) {
					i32 par = fr->dparent[p - fr->np_main];
					if (fr->st[par * FRACTURE_BS + 13] > 0.5f && fr->st[p * FRACTURE_BS + 13] < 0.5f) {
						fracture_release(fr, p);
					}
				}
			}

			// Reaction drag on dynamic colliding rigid body
			if (r[7] > 0.0f && body_ptrs != NULL && body_ptrs[bi] != NULL) {
				f32 drag = fminf(0.10f * (f32)hit_chunks, 0.40f);
				physics_body_apply_impulse(body_ptrs[bi], (vec4_t){-vx * drag, -vy * drag, -vz * drag, 0.0f});
			}
		}
	}
}

// External forces (force fields, fluid grid soak, ocean buoyancy/drag) before GPU step
static void fracture_apply_external(mesh_fracture_t *fr, f32 dt, physics_sim_t *grid) {
	vec4_t           g     = physics_get_gravity();
	i32              pull  = physics_field_any(0);
	physics_ocean_t *ocean = physics_get_ocean();
	if (!pull && grid == NULL && ocean == NULL) {
		return;
	}
	for (i32 b = 0; b < fr->np; b++) {
		if (!fracture_dynamic(fr, b)) {
			continue;
		}
		f32   *s = fr->st + b * FRACTURE_BS;
		vec4_t p = {s[0], s[1], s[2], 1.0f};
		if (pull) {
			vec4_t f = physics_field_force(p);
			s[7] += f.x * dt;
			s[8] += f.y * dt;
			s[9] += f.z * dt;
		}
		vec4_t u;
		f32    wet;
		if (grid != NULL && physics_sim_sample(grid, p, &u, &wet) && wet > 0.0f) {
			f32 k = fminf(FRACTURE_SOAK * dt, 1.0f) * wet;
			s[7] += (u.x - s[7]) * k;
			s[8] += (u.y - s[8]) * k;
			s[9] += (u.z - s[9]) * k;
		}
		vec4_t odisp, ovel;
		if (ocean != NULL && physics_ocean_sample(ocean, p.x, p.y, &odisp, &ovel)) {
			f32 surf = ocean->base_z + odisp.z;
			f32 r    = fmaxf(fr->rad[b], 0.02f);
			f32 sub  = fminf(fmaxf((surf - (p.z - r)) / (2.0f * r), 0.0f), 1.0f);
			if (sub > 0.0f) {
				f32 k = 1.0f - expf(-3.5f * sub * dt);
				s[7] += (ovel.x - s[7]) * k;
				s[8] += (ovel.y - s[8]) * k;
				s[9] += (ovel.z - s[9]) * k;
				s[9] += -g.z * sub * (ocean->buoyancy / 2.5f) * dt;
				f32 ad = expf(-2.5f * sub * dt);
				s[10] *= ad;
				s[11] *= ad;
				s[12] *= ad;
			}
		}
	}
}

static vec4_t fracture_vert(f32 *p, i32 i) {
	return (vec4_t){p[i * 3], p[i * 3 + 1], p[i * 3 + 2], 1.0f};
}

static i32 fracture_cell(f32 x, f32 mn, f32 cell, i32 n) {
	i32 i = (i32)floorf((x - mn) / cell);
	return i < 0 ? 0 : i >= n ? n - 1 : i;
}

// Shell thickness per vertex, limited by the distance to the opposite surface so thin parts do not poke through
static f32 *fracture_thickness(mesh_geo_t *in, f32 thick) {
	i32  nv  = in->vertex_count;
	i32  nt  = in->index_count / 3;
	f32 *ip  = in->pos;
	u32 *ii  = in->ind;
	f32 *th  = malloc(sizeof(f32) * nv);
	f32  len = thick / FRACTURE_WALL;

	f32 mn[3] = {1e9f, 1e9f, 1e9f};
	f32 mx[3] = {-1e9f, -1e9f, -1e9f};
	for (i32 i = 0; i < nv * 3; i++) {
		mn[i % 3] = fminf(mn[i % 3], ip[i]);
		mx[i % 3] = fmaxf(mx[i % 3], ip[i]);
	}
	f32 cell = fmaxf(fmaxf(len, fmaxf(mx[0] - mn[0], fmaxf(mx[1] - mn[1], mx[2] - mn[2])) / 64.0f), 1e-6f);
	i32 n[3];
	for (i32 a = 0; a < 3; a++) {
		n[a] = (i32)((mx[a] - mn[a]) / cell) + 1;
	}

	i32  cells = n[0] * n[1] * n[2];
	i32 *gs    = calloc(cells + 1, sizeof(i32));
	i32 *gl    = NULL;
	i32  lo[3], hi[3];
	for (i32 fill = 0; fill < 2; fill++) {
		for (i32 t = 0; t < nt; t++) {
			for (i32 a = 0; a < 3; a++) {
				f32 x = ip[ii[t * 3] * 3 + a], y = ip[ii[t * 3 + 1] * 3 + a], z = ip[ii[t * 3 + 2] * 3 + a];
				lo[a] = fracture_cell(fminf(x, fminf(y, z)), mn[a], cell, n[a]);
				hi[a] = fracture_cell(fmaxf(x, fmaxf(y, z)), mn[a], cell, n[a]);
			}
			for (i32 z = lo[2]; z <= hi[2]; z++) {
				for (i32 y = lo[1]; y <= hi[1]; y++) {
					for (i32 x = lo[0]; x <= hi[0]; x++) {
						i32 c = (z * n[1] + y) * n[0] + x;
						if (fill) {
							gl[--gs[c]] = t;
						}
						else {
							gs[c]++;
						}
					}
				}
			}
		}
		if (!fill) {
			for (i32 c = 1; c < cells; c++) {
				gs[c] += gs[c - 1];
			}
			gs[cells] = gs[cells - 1];
			gl        = malloc(sizeof(i32) * math_max(gs[cells], 1));
		}
	}

	i32 *stamp = malloc(sizeof(i32) * nt);
	for (i32 t = 0; t < nt; t++) {
		stamp[t] = -1;
	}
	for (i32 v = 0; v < nv; v++) {
		vec4_t o    = fracture_vert(ip, v);
		ray_t  r    = {o, vec4_norm(vec4_mult(fracture_vert(in->nor, v), -1.0f))};
		f32    best = len;
		for (i32 a = 0; a < 3; a++) {
			f32 x = (&o.x)[a], y = x + (&r.dir.x)[a] * len;
			lo[a] = fracture_cell(fminf(x, y), mn[a], cell, n[a]);
			hi[a] = fracture_cell(fmaxf(x, y), mn[a], cell, n[a]);
		}
		for (i32 z = lo[2]; z <= hi[2]; z++) {
			for (i32 y = lo[1]; y <= hi[1]; y++) {
				for (i32 x = lo[0]; x <= hi[0]; x++) {
					i32 c = (z * n[1] + y) * n[0] + x;
					for (i32 j = gs[c]; j < gs[c + 1]; j++) {
						i32 t = gl[j];
						if (stamp[t] == v) {
							continue;
						}
						stamp[t] = v;
						vec4_t h =
						    ray_intersect_triangle(&r, fracture_vert(ip, ii[t * 3]), fracture_vert(ip, ii[t * 3 + 1]), fracture_vert(ip, ii[t * 3 + 2]), false);
						f32 d = vec4_isnan(h) ? best : vec4_dist(h, o);
						if (d > len * 0.001f) {
							best = fminf(best, d);
						}
					}
				}
			}
		}
		th[v] = fminf(thick, best * FRACTURE_WALL);
	}
	free(stamp);
	free(gs);
	free(gl);
	return th;
}

// Solid 3D Volumetric Voronoi Clipper (with Jagged Cracks + Concrete Relief)

typedef struct {
	f32 pos[3];
	f32 nor[3];
	f32 enor[3]; // Shell mode: smooth welded extrusion normal
	f32 tex[2];
	f32 thick;    // Shell mode: per-vertex shell thickness
	u8  interior; // 1 = interior cap vertex (receives extra craggy concrete relief)
} fr_vtx_t;

typedef struct {
	fr_vtx_t v[3];
	f32      cap_n[3];
	u32      cap_key;
	u8       is_cap;
	u8       bnd_mask; // Shell mode: bit k = edge k->(k+1)%3 is a boundary/cut edge
} fr_tri_t;

typedef struct {
	fr_tri_t *data;
	i32       count;
	i32       cap;
} fr_mesh_t;

static void fr_mesh_push(fr_mesh_t *m, const fr_tri_t *t) {
	if (m->count >= m->cap) {
		m->cap  = m->cap > 0 ? m->cap * 2 : 64;
		m->data = realloc(m->data, sizeof(fr_tri_t) * m->cap);
	}
	m->data[m->count++] = *t;
}

static fr_vtx_t fr_vtx_lerp(const fr_vtx_t *a, const fr_vtx_t *b, f32 t) {
	fr_vtx_t r;
	for (i32 k = 0; k < 3; k++) {
		r.pos[k]  = a->pos[k] + (b->pos[k] - a->pos[k]) * t;
		r.nor[k]  = a->nor[k] + (b->nor[k] - a->nor[k]) * t;
		r.enor[k] = a->enor[k] + (b->enor[k] - a->enor[k]) * t;
	}
	f32 nl = sqrtf(r.nor[0] * r.nor[0] + r.nor[1] * r.nor[1] + r.nor[2] * r.nor[2]);
	if (nl > 1e-6f) {
		r.nor[0] /= nl;
		r.nor[1] /= nl;
		r.nor[2] /= nl;
	}
	f32 el = sqrtf(r.enor[0] * r.enor[0] + r.enor[1] * r.enor[1] + r.enor[2] * r.enor[2]);
	if (el > 1e-6f) {
		r.enor[0] /= el;
		r.enor[1] /= el;
		r.enor[2] /= el;
	}
	r.tex[0]   = a->tex[0] + (b->tex[0] - a->tex[0]) * t;
	r.tex[1]   = a->tex[1] + (b->tex[1] - a->tex[1]) * t;
	r.thick    = a->thick + (b->thick - a->thick) * t;
	r.interior = 0;
	return r;
}

typedef struct {
	f32 a[3];
	f32 b[3];
	f32 au, av;
	f32 bu, bv;
	u8  used;
} fr_seg_t;

static f32 fr_cross2(f32 ax, f32 ay, f32 bx, f32 by, f32 cx, f32 cy) {
	return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
}

static bool fr_pt_in_tri2(f32 px, f32 py, f32 ax, f32 ay, f32 bx, f32 by, f32 cx, f32 cy) {
	f32 c1 = fr_cross2(ax, ay, bx, by, px, py);
	f32 c2 = fr_cross2(bx, by, cx, cy, px, py);
	f32 c3 = fr_cross2(cx, cy, ax, ay, px, py);
	return c1 >= -1e-7f && c2 >= -1e-7f && c3 >= -1e-7f;
}

// Emit a cap triangle (subdividing large ones with 1 interior centroid vertex for rocky relief)
static void fr_emit_cap_tri(fr_mesh_t *dst, const f32 a[3], const f32 b[3], const f32 c[3], const f32 n[3], const f32 u[3], const f32 v[3], u32 cap_key,
                            f32 min_sub_area) {
	f32 e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
	f32 e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
	f32 cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
	f32 area = 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
	if (area < 1e-9f) {
		return;
	}
	fr_vtx_t va = {0}, vb = {0}, vc = {0};
	memcpy(va.pos, a, sizeof(f32) * 3);
	memcpy(vb.pos, b, sizeof(f32) * 3);
	memcpy(vc.pos, c, sizeof(f32) * 3);
	memcpy(va.nor, n, sizeof(f32) * 3);
	memcpy(vb.nor, n, sizeof(f32) * 3);
	memcpy(vc.nor, n, sizeof(f32) * 3);
	va.tex[0]   = a[0] * u[0] + a[1] * u[1] + a[2] * u[2];
	va.tex[1]   = a[0] * v[0] + a[1] * v[1] + a[2] * v[2];
	vb.tex[0]   = b[0] * u[0] + b[1] * u[1] + b[2] * u[2];
	vb.tex[1]   = b[0] * v[0] + b[1] * v[1] + b[2] * v[2];
	vc.tex[0]   = c[0] * u[0] + c[1] * u[1] + c[2] * u[2];
	vc.tex[1]   = c[0] * v[0] + c[1] * v[1] + c[2] * v[2];
	va.interior = vb.interior = vc.interior = 0;

	if (min_sub_area > 0.0f && area > min_sub_area) {
		fr_vtx_t vm = {0};
		for (i32 k = 0; k < 3; k++) {
			vm.pos[k] = (a[k] + b[k] + c[k]) / 3.0f;
			vm.nor[k] = n[k];
		}
		vm.tex[0]   = (va.tex[0] + vb.tex[0] + vc.tex[0]) / 3.0f;
		vm.tex[1]   = (va.tex[1] + vb.tex[1] + vc.tex[1]) / 3.0f;
		vm.interior = 1;
		fr_tri_t t  = {0};
		memcpy(t.cap_n, n, sizeof(f32) * 3);
		t.cap_key = cap_key;
		t.is_cap  = 1;
		t.v[0]    = va;
		t.v[1]    = vb;
		t.v[2]    = vm;
		fr_mesh_push(dst, &t);
		t.v[0] = vb;
		t.v[1] = vc;
		t.v[2] = vm;
		fr_mesh_push(dst, &t);
		t.v[0] = vc;
		t.v[1] = va;
		t.v[2] = vm;
		fr_mesh_push(dst, &t);
	}
	else {
		fr_tri_t t = {0};
		t.v[0]     = va;
		t.v[1]     = vb;
		t.v[2]     = vc;
		memcpy(t.cap_n, n, sizeof(f32) * 3);
		t.cap_key = cap_key;
		t.is_cap  = 1;
		fr_mesh_push(dst, &t);
	}
}

// Triangulate a simple 2D CCW polygon loop using ear clipping
static void fr_triangulate_loop(fr_mesh_t *dst, f32 *pts3, f32 *pts2, i32 count, const f32 n[3], const f32 u[3], const f32 v[3], u32 cap_key,
                                f32 min_sub_area) {
	if (count < 3) {
		return;
	}
	// Check if convex (fast centroid fan with interior ring for rocky relief!)
	bool convex = true;
	for (i32 i = 0; i < count; i++) {
		i32 i0 = i, i1 = (i + 1) % count, i2 = (i + 2) % count;
		if (fr_cross2(pts2[i0 * 2], pts2[i0 * 2 + 1], pts2[i1 * 2], pts2[i1 * 2 + 1], pts2[i2 * 2], pts2[i2 * 2 + 1]) < -1e-6f) {
			convex = false;
			break;
		}
	}
	if (convex) {
		f32 cen[3] = {0, 0, 0};
		for (i32 i = 0; i < count; i++) {
			cen[0] += pts3[i * 3];
			cen[1] += pts3[i * 3 + 1];
			cen[2] += pts3[i * 3 + 2];
		}
		cen[0] /= count;
		cen[1] /= count;
		cen[2] /= count;
		if (min_sub_area > 0.0f && count <= 32) {
			// Concentric inner ring + centroid: organic multi-faceted broken concrete (no single-peak star artifact!)
			fr_vtx_t vc = {0};
			memcpy(vc.pos, cen, sizeof(f32) * 3);
			memcpy(vc.nor, n, sizeof(f32) * 3);
			vc.tex[0]   = cen[0] * u[0] + cen[1] * u[1] + cen[2] * u[2];
			vc.tex[1]   = cen[0] * v[0] + cen[1] * v[1] + cen[2] * v[2];
			vc.interior = 1;
			fr_vtx_t ring[32];
			memset(ring, 0, sizeof(ring));
			for (i32 i = 0; i < count; i++) {
				f32 *a = pts3 + i * 3;
				for (i32 k = 0; k < 3; k++) {
					ring[i].pos[k] = cen[k] + (a[k] - cen[k]) * 0.54f;
					ring[i].nor[k] = n[k];
				}
				ring[i].tex[0]   = ring[i].pos[0] * u[0] + ring[i].pos[1] * u[1] + ring[i].pos[2] * u[2];
				ring[i].tex[1]   = ring[i].pos[0] * v[0] + ring[i].pos[1] * v[1] + ring[i].pos[2] * v[2];
				ring[i].interior = 1;
			}
			for (i32 i = 0; i < count; i++) {
				i32      inext = (i + 1) % count;
				f32     *a     = pts3 + i * 3;
				f32     *b     = pts3 + inext * 3;
				fr_vtx_t va = {0}, vb = {0};
				memcpy(va.pos, a, sizeof(f32) * 3);
				memcpy(vb.pos, b, sizeof(f32) * 3);
				memcpy(va.nor, n, sizeof(f32) * 3);
				memcpy(vb.nor, n, sizeof(f32) * 3);
				va.tex[0]   = a[0] * u[0] + a[1] * u[1] + a[2] * u[2];
				va.tex[1]   = a[0] * v[0] + a[1] * v[1] + a[2] * v[2];
				vb.tex[0]   = b[0] * u[0] + b[1] * u[1] + b[2] * u[2];
				vb.tex[1]   = b[0] * v[0] + b[1] * v[1] + b[2] * v[2];
				va.interior = vb.interior = 0;
				fr_tri_t t                = {0};
				memcpy(t.cap_n, n, sizeof(f32) * 3);
				t.cap_key = cap_key;
				t.is_cap  = 1;
				// Outer quad split into 2 tris + inner tri to centroid
				t.v[0] = va;
				t.v[1] = vb;
				t.v[2] = ring[inext];
				fr_mesh_push(dst, &t);
				t.v[0] = va;
				t.v[1] = ring[inext];
				t.v[2] = ring[i];
				fr_mesh_push(dst, &t);
				t.v[0] = ring[i];
				t.v[1] = ring[inext];
				t.v[2] = vc;
				fr_mesh_push(dst, &t);
			}
		}
		else {
			for (i32 i = 1; i + 1 < count; i++) {
				fr_emit_cap_tri(dst, pts3, pts3 + i * 3, pts3 + (i + 1) * 3, n, u, v, cap_key, 0.0f);
			}
		}
		return;
	}

	// General ear clipping for non-convex polygons
	i32 *idx = malloc(sizeof(i32) * count);
	for (i32 i = 0; i < count; i++) {
		idx[i] = i;
	}
	i32 rem   = count;
	i32 guard = count * count + 16;
	while (rem > 3 && guard-- > 0) {
		bool found = false;
		for (i32 i = 0; i < rem; i++) {
			i32 ip = idx[(i + rem - 1) % rem];
			i32 ic = idx[i];
			i32 in = idx[(i + 1) % rem];
			f32 ax = pts2[ip * 2], ay = pts2[ip * 2 + 1];
			f32 bx = pts2[ic * 2], by = pts2[ic * 2 + 1];
			f32 cx = pts2[in * 2], cy = pts2[in * 2 + 1];
			if (fr_cross2(ax, ay, bx, by, cx, cy) <= 1e-8f) {
				continue;
			}
			bool any_in = false;
			for (i32 j = 0; j < rem; j++) {
				i32 k = idx[j];
				if (k == ip || k == ic || k == in) {
					continue;
				}
				if (fr_pt_in_tri2(pts2[k * 2], pts2[k * 2 + 1], ax, ay, bx, by, cx, cy)) {
					any_in = true;
					break;
				}
			}
			if (!any_in) {
				fr_emit_cap_tri(dst, pts3 + ip * 3, pts3 + ic * 3, pts3 + in * 3, n, u, v, cap_key, min_sub_area);
				for (i32 j = i; j + 1 < rem; j++) {
					idx[j] = idx[j + 1];
				}
				rem--;
				found = true;
				break;
			}
		}
		if (!found) {
			break;
		}
	}
	if (rem == 3) {
		fr_emit_cap_tri(dst, pts3 + idx[0] * 3, pts3 + idx[1] * 3, pts3 + idx[2] * 3, n, u, v, cap_key, min_sub_area);
	}
	free(idx);
}

// Clip mesh against half-space dot(n, q) <= d and cap the cut face
static void fracture_clip_halfspace(fr_mesh_t *m, fr_mesh_t *tmp, const f32 n[3], f32 d, u32 cap_key, f32 min_sub_area) {
	if (m->count == 0) {
		return;
	}
	f32 smin = 1e9f, smax = -1e9f;
	for (i32 i = 0; i < m->count; i++) {
		fr_tri_t *t = &m->data[i];
		for (i32 k = 0; k < 3; k++) {
			f32 s = t->v[k].pos[0] * n[0] + t->v[k].pos[1] * n[1] + t->v[k].pos[2] * n[2] - d;
			if (s < smin) {
				smin = s;
			}
			if (s > smax) {
				smax = s;
			}
		}
	}
	if (smax <= 1e-6f) {
		return; // Fully inside
	}
	if (smin >= -1e-6f) {
		m->count = 0; // Fully outside
		return;
	}

	tmp->count          = 0;
	i32       seg_cap   = 64;
	i32       seg_count = 0;
	fr_seg_t *segs      = malloc(sizeof(fr_seg_t) * seg_cap);

	// Plane tangent basis (u, v) with u x v = +n
	f32 u[3], v[3];
	if (fabsf(n[0]) < 0.8f) {
		u[0] = 0.0f;
		u[1] = n[2];
		u[2] = -n[1];
	}
	else {
		u[0] = -n[2];
		u[1] = 0.0f;
		u[2] = n[0];
	}
	f32 ul = fmaxf(sqrtf(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]), 1e-6f);
	u[0] /= ul;
	u[1] /= ul;
	u[2] /= ul;
	v[0] = n[1] * u[2] - n[2] * u[1];
	v[1] = n[2] * u[0] - n[0] * u[2];
	v[2] = n[0] * u[1] - n[1] * u[0];

	for (i32 i = 0; i < m->count; i++) {
		fr_tri_t *t = &m->data[i];
		f32       sd[3];
		bool      in[3];
		i32       nin = 0;
		for (i32 k = 0; k < 3; k++) {
			sd[k] = t->v[k].pos[0] * n[0] + t->v[k].pos[1] * n[1] + t->v[k].pos[2] * n[2] - d;
			in[k] = sd[k] <= 0.0f;
			nin += in[k] ? 1 : 0;
		}
		if (nin == 0) {
			continue;
		}
		if (nin == 3) {
			fr_mesh_push(tmp, t);
			continue;
		}
		if (nin == 1) {
			i32      a   = in[0] ? 0 : in[1] ? 1 : 2;
			i32      b   = (a + 1) % 3;
			i32      c   = (a + 2) % 3;
			f32      tab = sd[a] / (sd[a] - sd[b]);
			f32      tac = sd[a] / (sd[a] - sd[c]);
			fr_vtx_t vab = fr_vtx_lerp(&t->v[a], &t->v[b], tab);
			fr_vtx_t vac = fr_vtx_lerp(&t->v[a], &t->v[c], tac);
			fr_tri_t nt  = *t;
			nt.v[0]      = t->v[a];
			nt.v[1]      = vab;
			nt.v[2]      = vac;
			fr_mesh_push(tmp, &nt);
			// Cap edge opposite kept edge (vab -> vac), so cap edge is vac -> vab
			f32 dx = vab.pos[0] - vac.pos[0], dy = vab.pos[1] - vac.pos[1], dz = vab.pos[2] - vac.pos[2];
			if (dx * dx + dy * dy + dz * dz > 1e-12f) {
				if (seg_count >= seg_cap) {
					seg_cap *= 2;
					segs = realloc(segs, sizeof(fr_seg_t) * seg_cap);
				}
				fr_seg_t *sg = &segs[seg_count++];
				memcpy(sg->a, vac.pos, sizeof(f32) * 3);
				memcpy(sg->b, vab.pos, sizeof(f32) * 3);
				sg->au   = sg->a[0] * u[0] + sg->a[1] * u[1] + sg->a[2] * u[2];
				sg->av   = sg->a[0] * v[0] + sg->a[1] * v[1] + sg->a[2] * v[2];
				sg->bu   = sg->b[0] * u[0] + sg->b[1] * u[1] + sg->b[2] * u[2];
				sg->bv   = sg->b[0] * v[0] + sg->b[1] * v[1] + sg->b[2] * v[2];
				sg->used = 0;
			}
		}
		else { // nin == 2
			i32      c   = !in[0] ? 0 : !in[1] ? 1 : 2;
			i32      a   = (c + 1) % 3;
			i32      b   = (c + 2) % 3;
			f32      tbc = sd[b] / (sd[b] - sd[c]);
			f32      tac = sd[a] / (sd[a] - sd[c]);
			fr_vtx_t vbc = fr_vtx_lerp(&t->v[b], &t->v[c], tbc);
			fr_vtx_t vac = fr_vtx_lerp(&t->v[a], &t->v[c], tac);
			fr_tri_t nt1 = *t, nt2 = *t;
			nt1.v[0] = t->v[a];
			nt1.v[1] = t->v[b];
			nt1.v[2] = vbc;
			nt2.v[0] = t->v[a];
			nt2.v[1] = vbc;
			nt2.v[2] = vac;
			fr_mesh_push(tmp, &nt1);
			fr_mesh_push(tmp, &nt2);
			// Cap edge opposite kept edge (vbc -> vac), so cap edge is vac -> vbc
			f32 dx = vbc.pos[0] - vac.pos[0], dy = vbc.pos[1] - vac.pos[1], dz = vbc.pos[2] - vac.pos[2];
			if (dx * dx + dy * dy + dz * dz > 1e-12f) {
				if (seg_count >= seg_cap) {
					seg_cap *= 2;
					segs = realloc(segs, sizeof(fr_seg_t) * seg_cap);
				}
				fr_seg_t *sg = &segs[seg_count++];
				memcpy(sg->a, vac.pos, sizeof(f32) * 3);
				memcpy(sg->b, vbc.pos, sizeof(f32) * 3);
				sg->au   = sg->a[0] * u[0] + sg->a[1] * u[1] + sg->a[2] * u[2];
				sg->av   = sg->a[0] * v[0] + sg->a[1] * v[1] + sg->a[2] * v[2];
				sg->bu   = sg->b[0] * u[0] + sg->b[1] * u[1] + sg->b[2] * u[2];
				sg->bv   = sg->b[0] * v[0] + sg->b[1] * v[1] + sg->b[2] * v[2];
				sg->used = 0;
			}
		}
	}

	// Chain cut segments into closed 2D loops and cap them
	if (seg_count >= 3) {
		f32 *lp3 = malloc(sizeof(f32) * (seg_count + 2) * 3);
		f32 *lp2 = malloc(sizeof(f32) * (seg_count + 2) * 2);
		for (i32 s0 = 0; s0 < seg_count; s0++) {
			if (segs[s0].used) {
				continue;
			}
			segs[s0].used = 1;
			i32 lc        = 0;
			memcpy(lp3 + lc * 3, segs[s0].a, sizeof(f32) * 3);
			lp2[lc * 2]     = segs[s0].au;
			lp2[lc * 2 + 1] = segs[s0].av;
			lc++;
			f32 curu = segs[s0].bu, curv = segs[s0].bv;
			f32 cur3[3];
			memcpy(cur3, segs[s0].b, sizeof(f32) * 3);
			f32 startu = segs[s0].au, startv = segs[s0].av;

			for (i32 step = 0; step < seg_count; step++) {
				f32 dsu = curu - startu, dsv = curv - startv;
				if (lc >= 3 && dsu * dsu + dsv * dsv < 1e-8f) {
					break;
				}
				i32 best = -1;
				f32 bd   = 1e-5f;
				for (i32 j = 0; j < seg_count; j++) {
					if (segs[j].used) {
						continue;
					}
					f32 du = segs[j].au - curu, dv = segs[j].av - curv;
					f32 dd = du * du + dv * dv;
					if (dd < bd) {
						bd   = dd;
						best = j;
					}
				}
				if (best < 0) {
					// Relaxed snap for numerical tolerance
					bd = 4e-3f;
					for (i32 j = 0; j < seg_count; j++) {
						if (segs[j].used) {
							continue;
						}
						f32 du = segs[j].au - curu, dv = segs[j].av - curv;
						f32 dd = du * du + dv * dv;
						if (dd < bd) {
							bd   = dd;
							best = j;
						}
					}
				}
				if (best < 0) {
					break;
				}
				segs[best].used = 1;
				memcpy(lp3 + lc * 3, cur3, sizeof(f32) * 3);
				lp2[lc * 2]     = curu;
				lp2[lc * 2 + 1] = curv;
				lc++;
				curu = segs[best].bu;
				curv = segs[best].bv;
				memcpy(cur3, segs[best].b, sizeof(f32) * 3);
			}
			// Check positive 2D signed area
			if (lc >= 3) {
				f32 area2 = 0.0f;
				for (i32 k = 0; k < lc; k++) {
					i32 kn = (k + 1) % lc;
					area2 += lp2[k * 2] * lp2[kn * 2 + 1] - lp2[kn * 2] * lp2[k * 2 + 1];
				}
				if (area2 > 1e-8f) {
					fr_triangulate_loop(tmp, lp3, lp2, lc, n, u, v, cap_key, min_sub_area);
				}
			}
		}
		free(lp3);
		free(lp2);
	}
	free(segs);

	// Swap m and tmp
	fr_tri_t *sd = m->data;
	i32       sc = m->cap;
	m->data      = tmp->data;
	m->count     = tmp->count;
	m->cap       = tmp->cap;
	tmp->data    = sd;
	tmp->count   = 0;
	tmp->cap     = sc;
}

// Clip open shell mesh against half-space dot(n, q) <= d, marking new cut edges in bnd_mask
static void fracture_clip_halfspace_shell(fr_mesh_t *m, fr_mesh_t *tmp, const f32 n[3], f32 d) {
	if (m->count == 0) {
		return;
	}
	f32 smin = 1e9f, smax = -1e9f;
	for (i32 i = 0; i < m->count; i++) {
		fr_tri_t *t = &m->data[i];
		for (i32 k = 0; k < 3; k++) {
			f32 s = t->v[k].pos[0] * n[0] + t->v[k].pos[1] * n[1] + t->v[k].pos[2] * n[2] - d;
			if (s < smin) {
				smin = s;
			}
			if (s > smax) {
				smax = s;
			}
		}
	}
	if (smax < -1e-6f) {
		return; // Strictly inside
	}
	if (smin >= -1e-6f) {
		m->count = 0; // Fully outside
		return;
	}

	tmp->count = 0;
	for (i32 i = 0; i < m->count; i++) {
		fr_tri_t *t = &m->data[i];
		f32       sd[3];
		bool      in[3];
		i32       nin = 0;
		for (i32 k = 0; k < 3; k++) {
			sd[k] = t->v[k].pos[0] * n[0] + t->v[k].pos[1] * n[1] + t->v[k].pos[2] * n[2] - d;
			in[k] = sd[k] <= 0.0f;
			nin += in[k] ? 1 : 0;
		}
		if (nin == 0) {
			continue;
		}
		if (nin == 3) {
			fr_tri_t nt = *t;
			for (i32 k = 0; k < 3; k++) {
				i32 kn = (k + 1) % 3;
				if (fabsf(sd[k]) <= 1e-6f && fabsf(sd[kn]) <= 1e-6f) {
					nt.bnd_mask |= (u8)(1u << k);
				}
			}
			fr_mesh_push(tmp, &nt);
			continue;
		}
		if (nin == 1) {
			i32 a   = in[0] ? 0 : in[1] ? 1 : 2;
			i32 b   = (a + 1) % 3;
			i32 c   = (a + 2) % 3;
			f32 tab = sd[a] / (sd[a] - sd[b]);
			f32 tac = sd[a] / (sd[a] - sd[c]);
			if (tab <= 1e-6f || tac <= 1e-6f) {
				continue;
			}
			fr_vtx_t vab  = fr_vtx_lerp(&t->v[a], &t->v[b], tab);
			fr_vtx_t vac  = fr_vtx_lerp(&t->v[a], &t->v[c], tac);
			u8       e_ab = (t->bnd_mask >> a) & 1u;
			u8       e_ca = (t->bnd_mask >> c) & 1u;
			fr_tri_t nt   = *t;
			nt.v[0]       = t->v[a];
			nt.v[1]       = vab;
			nt.v[2]       = vac;
			nt.bnd_mask   = (u8)((e_ab << 0) | (1u << 1) | (e_ca << 2));
			fr_mesh_push(tmp, &nt);
		}
		else { // nin == 2
			i32 c    = !in[0] ? 0 : !in[1] ? 1 : 2;
			i32 a    = (c + 1) % 3;
			i32 b    = (c + 2) % 3;
			f32 tbc  = sd[b] / (sd[b] - sd[c]);
			f32 tac  = sd[a] / (sd[a] - sd[c]);
			u8  e_ab = (t->bnd_mask >> a) & 1u;
			u8  e_bc = (t->bnd_mask >> b) & 1u;
			u8  e_ca = (t->bnd_mask >> c) & 1u;
			if (tbc <= 1e-6f && tac <= 1e-6f) {
				continue;
			}
			if (tbc <= 1e-6f) {
				fr_vtx_t vac = fr_vtx_lerp(&t->v[a], &t->v[c], tac);
				fr_tri_t nt  = *t;
				nt.v[0]      = t->v[a];
				nt.v[1]      = t->v[b];
				nt.v[2]      = vac;
				nt.bnd_mask  = (u8)((e_ab << 0) | (1u << 1) | (e_ca << 2));
				fr_mesh_push(tmp, &nt);
			}
			else if (tac <= 1e-6f) {
				fr_vtx_t vbc = fr_vtx_lerp(&t->v[b], &t->v[c], tbc);
				fr_tri_t nt  = *t;
				nt.v[0]      = t->v[a];
				nt.v[1]      = t->v[b];
				nt.v[2]      = vbc;
				nt.bnd_mask  = (u8)((e_ab << 0) | (e_bc << 1) | (1u << 2));
				fr_mesh_push(tmp, &nt);
			}
			else {
				fr_vtx_t vbc = fr_vtx_lerp(&t->v[b], &t->v[c], tbc);
				fr_vtx_t vac = fr_vtx_lerp(&t->v[a], &t->v[c], tac);
				fr_tri_t nt1 = *t, nt2 = *t;
				nt1.v[0]     = t->v[a];
				nt1.v[1]     = t->v[b];
				nt1.v[2]     = vbc;
				nt1.bnd_mask = (u8)((e_ab << 0) | (e_bc << 1));
				nt2.v[0]     = t->v[a];
				nt2.v[1]     = vbc;
				nt2.v[2]     = vac;
				nt2.bnd_mask = (u8)((1u << 1) | (e_ca << 2));
				fr_mesh_push(tmp, &nt1);
				fr_mesh_push(tmp, &nt2);
			}
		}
	}

	// Swap m and tmp
	fr_tri_t *sd = m->data;
	i32       sc = m->cap;
	m->data      = tmp->data;
	m->count     = tmp->count;
	m->cap       = tmp->cap;
	tmp->data    = sd;
	tmp->count   = 0;
	tmp->cap     = sc;
}

// Subdivide long triangles in a component mesh so jagged warped cracks have smooth resolution
static void fracture_subdivide_long(fr_mesh_t *m, f32 max_edge, i32 max_tris) {
	f32 max_e2 = max_edge * max_edge;
	for (i32 pass = 0; pass < 8; pass++) {
		bool any = false;
		i32  n   = m->count;
		if (n >= max_tris) {
			break;
		}
		for (i32 i = 0; i < n; i++) {
			if (m->count >= max_tris) {
				break;
			}
			fr_tri_t t = m->data[i];
			f32      l2[3];
			i32      longest = 0;
			for (i32 k = 0; k < 3; k++) {
				i32 kn = (k + 1) % 3;
				f32 dx = t.v[kn].pos[0] - t.v[k].pos[0];
				f32 dy = t.v[kn].pos[1] - t.v[k].pos[1];
				f32 dz = t.v[kn].pos[2] - t.v[k].pos[2];
				l2[k]  = dx * dx + dy * dy + dz * dz;
				if (l2[k] > l2[longest]) {
					longest = k;
				}
			}
			if (l2[longest] <= max_e2) {
				continue;
			}
			any          = true;
			i32      a   = longest;
			i32      b   = (a + 1) % 3;
			i32      c   = (a + 2) % 3;
			fr_vtx_t mid = fr_vtx_lerp(&t.v[a], &t.v[b], 0.5f);
			u8       eab = (t.bnd_mask >> a) & 1u;
			u8       ebc = (t.bnd_mask >> b) & 1u;
			u8       eca = (t.bnd_mask >> c) & 1u;
			fr_tri_t t1 = t, t2 = t;
			t1.v[0]     = t.v[a];
			t1.v[1]     = mid;
			t1.v[2]     = t.v[c];
			t1.bnd_mask = (u8)((eab << 0) | (eca << 2));
			t2.v[0]     = mid;
			t2.v[1]     = t.v[b];
			t2.v[2]     = t.v[c];
			t2.bnd_mask = (u8)((eab << 0) | (ebc << 1));
			m->data[i]  = t1;
			fr_mesh_push(m, &t2);
		}
		if (!any) {
			break;
		}
	}
}

// Union-find for component detection
static i32 fr_uf_find(i32 *par, i32 x) {
	while (par[x] != x) {
		par[x] = par[par[x]];
		x      = par[x];
	}
	return x;
}

static void fr_uf_union(i32 *par, i32 a, i32 b) {
	a = fr_uf_find(par, a);
	b = fr_uf_find(par, b);
	if (a != b) {
		par[b] = a;
	}
}

typedef struct {
	i32 idx;
	f32 d2;
} fr_nbr_t;

static int fr_nbr_cmp(const void *a, const void *b) {
	f32 da = ((const fr_nbr_t *)a)->d2;
	f32 db = ((const fr_nbr_t *)b)->d2;
	return da < db ? -1 : da > db ? 1 : 0;
}

// Build a crisp, lightweight angular faceted concrete rubble shard (12-triangle perturbed octahedron/block = 36 verts)
static void fr_build_debris_shard(mesh_fracture_t *fr, i32 seed_idx, f32 rad, f32 *pos_out, f32 *nor_out, f32 *tex_out, u32 *ind_out, i32 *out_nv,
                                  i32 *out_ni) {
	// 8 vertices of a perturbed angular concrete lump (looks like broken concrete rock, not a sphere!)
	const f32 base_v[8][3] = {
	    {-1.0f, -1.0f, -1.0f}, {1.0f, -1.0f, -1.0f}, {1.0f, 1.0f, -1.0f}, {-1.0f, 1.0f, -1.0f},
	    {-1.0f, -1.0f, 1.0f},  {1.0f, -1.0f, 1.0f},  {1.0f, 1.0f, 1.0f},  {-1.0f, 1.0f, 1.0f},
	};
	const u32 tris[12][3] = {
	    {0, 2, 1}, {0, 3, 2}, // -Z
	    {4, 5, 6}, {4, 6, 7}, // +Z
	    {0, 1, 5}, {0, 5, 4}, // -Y
	    {2, 3, 7}, {2, 7, 6}, // +Y
	    {0, 4, 7}, {0, 7, 3}, // -X
	    {1, 2, 6}, {1, 6, 5}, // +X
	};
	f32 sx = rad * (0.62f + 0.90f * fracture_rnd(fr, seed_idx * 3.1f + 1.0f));
	f32 sy = rad * (0.50f + 0.80f * fracture_rnd(fr, seed_idx * 5.7f + 2.0f));
	f32 sz = rad * (0.34f + 0.66f * fracture_rnd(fr, seed_idx * 8.3f + 3.0f));

	f32 v[8][3];
	for (i32 i = 0; i < 8; i++) {
		f32 jx  = 0.55f + 0.78f * fracture_rnd(fr, seed_idx * 13.7f + i * 3.1f);
		f32 jy  = 0.55f + 0.78f * fracture_rnd(fr, seed_idx * 17.3f + i * 5.3f);
		f32 jz  = 0.55f + 0.78f * fracture_rnd(fr, seed_idx * 23.1f + i * 7.9f);
		v[i][0] = base_v[i][0] * sx * jx * 0.72f;
		v[i][1] = base_v[i][1] * sy * jy * 0.72f;
		v[i][2] = base_v[i][2] * sz * jz * 0.72f;
	}
	for (i32 f = 0; f < 12; f++) {
		f32 *a     = v[tris[f][0]];
		f32 *b     = v[tris[f][1]];
		f32 *c     = v[tris[f][2]];
		f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
		f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
		f32  nx = e1[1] * e2[2] - e1[2] * e2[1], ny = e1[2] * e2[0] - e1[0] * e2[2], nz = e1[0] * e2[1] - e1[1] * e2[0];
		f32  nl = fmaxf(sqrtf(nx * nx + ny * ny + nz * nz), 1e-6f);
		nx /= nl;
		ny /= nl;
		nz /= nl;
		f32 *pts[3] = {a, b, c};
		for (i32 k = 0; k < 3; k++) {
			i32 vi              = f * 3 + k;
			pos_out[vi * 3]     = pts[k][0];
			pos_out[vi * 3 + 1] = pts[k][1];
			pos_out[vi * 3 + 2] = pts[k][2];
			nor_out[vi * 3]     = nx;
			nor_out[vi * 3 + 1] = ny;
			nor_out[vi * 3 + 2] = nz;
			tex_out[vi * 2]     = k == 1 ? 1.0f : 0.0f;
			tex_out[vi * 2 + 1] = k == 2 ? 1.0f : 0.0f;
			ind_out[vi]         = (u32)vi;
		}
	}
	*out_nv = 36;
	*out_ni = 36;
}

typedef struct {
	f32 pos[3];
	i32 orig;
} fr_weld_t;

static int fr_weld_cmp(const void *pa, const void *pb) {
	const fr_weld_t *a = (const fr_weld_t *)pa;
	const fr_weld_t *b = (const fr_weld_t *)pb;
	for (i32 k = 0; k < 3; k++) {
		if (fabsf(a->pos[k] - b->pos[k]) > 2e-4f) {
			return a->pos[k] < b->pos[k] ? -1 : 1;
		}
	}
	return 0;
}

typedef struct {
	i32 a;
	i32 b;
} fr_pair_t;

// Eliminate rest-state sphere overlaps between adjacent main chunks so chunks released with Blast = 0 do not pop outward
static void fracture_resolve_rest_overlaps(mesh_fracture_t *fr) {
	i32 np = fr->np_main;
	if (np <= 1) {
		return;
	}
	i32        pcap = math_max(np * 8, 64);
	i32        pcnt = 0;
	fr_pair_t *prs  = malloc(sizeof(fr_pair_t) * (size_t)pcap);
	for (i32 a = 0; a < np; a++) {
		f32 ax = fr->pc[a * 4], ay = fr->pc[a * 4 + 1], az = fr->pc[a * 4 + 2];
		f32 ra = fr->rad[a];
		for (i32 b = a + 1; b < np; b++) {
			f32 dx = fr->pc[b * 4] - ax, dy = fr->pc[b * 4 + 1] - ay, dz = fr->pc[b * 4 + 2] - az;
			f32 rr = ra + fr->rad[b] + 0.01f;
			if (dx * dx + dy * dy + dz * dz <= rr * rr) {
				if (pcnt >= pcap) {
					pcap *= 2;
					prs = realloc(prs, sizeof(fr_pair_t) * (size_t)pcap);
				}
				prs[pcnt++] = (fr_pair_t){a, b};
			}
		}
	}
	if (pcnt == 0) {
		free(prs);
		return;
	}

	f32 *orig_r = malloc(sizeof(f32) * (size_t)(np * FRACTURE_K));
	for (i32 p = 0; p < np; p++) {
		for (i32 i = 0; i < fr->sk[p]; i++) {
			f32 *l                     = fr->lp + (p * FRACTURE_K + i) * 3;
			orig_r[p * FRACTURE_K + i] = sqrtf(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
		}
	}

	// Phase 1: Nudge overlapping spheres inward away from neighbor chunks (clamped to orig_r)
	for (i32 iter = 0; iter < 10; iter++) {
		bool any = false;
		for (i32 pi = 0; pi < pcnt; pi++) {
			i32  a    = prs[pi].a;
			i32  b    = prs[pi].b;
			f32  rsum = fr->rp[a] + fr->rp[b] + 0.002f;
			f32  r2   = rsum * rsum;
			f32 *pca  = fr->pc + a * 4;
			f32 *pcb  = fr->pc + b * 4;
			i32  ska  = fr->sk[a];
			i32  skb  = fr->sk[b];
			for (i32 i = 0; i < ska; i++) {
				f32 *la = fr->lp + (a * FRACTURE_K + i) * 3;
				for (i32 j = 0; j < skb; j++) {
					f32 *lb = fr->lp + (b * FRACTURE_K + j) * 3;
					f32  ex = (pcb[0] + lb[0]) - (pca[0] + la[0]);
					f32  ey = (pcb[1] + lb[1]) - (pca[1] + la[1]);
					f32  ez = (pcb[2] + lb[2]) - (pca[2] + la[2]);
					f32  d2 = ex * ex + ey * ey + ez * ez;
					if (d2 >= r2) {
						continue;
					}
					any   = true;
					f32 d = sqrtf(d2);
					f32 ux, uy, uz;
					if (d > 1e-5f) {
						ux = ex / d;
						uy = ey / d;
						uz = ez / d;
					}
					else {
						ux     = pcb[0] - pca[0];
						uy     = pcb[1] - pca[1];
						uz     = pcb[2] - pca[2];
						f32 ul = sqrtf(ux * ux + uy * uy + uz * uz);
						if (ul > 1e-5f) {
							ux /= ul;
							uy /= ul;
							uz /= ul;
						}
						else {
							ux = 1.0f;
							uy = 0.0f;
							uz = 0.0f;
						}
					}
					f32 push = 0.5f * (rsum - d);
					la[0] -= ux * push;
					la[1] -= uy * push;
					la[2] -= uz * push;
					lb[0] += ux * push;
					lb[1] += uy * push;
					lb[2] += uz * push;
					f32 rla = sqrtf(la[0] * la[0] + la[1] * la[1] + la[2] * la[2]);
					f32 mra = orig_r[a * FRACTURE_K + i];
					if (rla > mra && rla > 1e-6f) {
						f32 s = mra / rla;
						la[0] *= s;
						la[1] *= s;
						la[2] *= s;
					}
					f32 rlb = sqrtf(lb[0] * lb[0] + lb[1] * lb[1] + lb[2] * lb[2]);
					f32 mrb = orig_r[b * FRACTURE_K + j];
					if (rlb > mrb && rlb > 1e-6f) {
						f32 s = mrb / rlb;
						lb[0] *= s;
						lb[1] *= s;
						lb[2] *= s;
					}
				}
			}
		}
		if (!any) {
			break;
		}
	}

	// Phase 2: Eliminate any remaining rest-state overlap
	for (i32 pi = 0; pi < pcnt; pi++) {
		i32  a   = prs[pi].a;
		i32  b   = prs[pi].b;
		f32 *pca = fr->pc + a * 4;
		f32 *pcb = fr->pc + b * 4;
		for (i32 i = 0; i < fr->sk[a];) {
			f32 *la      = fr->lp + (a * FRACTURE_K + i) * 3;
			bool dropped = false;
			for (i32 j = 0; j < fr->sk[b];) {
				f32 *lb   = fr->lp + (b * FRACTURE_K + j) * 3;
				f32  ex   = (pcb[0] + lb[0]) - (pca[0] + la[0]);
				f32  ey   = (pcb[1] + lb[1]) - (pca[1] + la[1]);
				f32  ez   = (pcb[2] + lb[2]) - (pca[2] + la[2]);
				f32  d    = sqrtf(ex * ex + ey * ey + ez * ez);
				f32  rsum = fr->rp[a] + fr->rp[b];
				if (d < rsum) {
					if (d < 0.35f * rsum && (fr->sk[a] > 1 || fr->sk[b] > 1)) {
						if (fr->sk[a] >= fr->sk[b] && fr->sk[a] > 1) {
							i32 last = --fr->sk[a];
							if (i < last) {
								memcpy(la, fr->lp + (a * FRACTURE_K + last) * 3, sizeof(f32) * 3);
							}
							dropped = true;
							break;
						}
						else if (fr->sk[b] > 1) {
							i32 last = --fr->sk[b];
							if (j < last) {
								memcpy(lb, fr->lp + (b * FRACTURE_K + last) * 3, sizeof(f32) * 3);
							}
							continue;
						}
					}
					f32 ratio = fmaxf(d * 0.98f / fmaxf(rsum, 1e-6f), 0.1f);
					fr->rp[a] = fmaxf(fr->rp[a] * ratio, 0.002f);
					fr->rp[b] = fmaxf(fr->rp[b] * ratio, 0.002f);
				}
				j++;
			}
			if (!dropped) {
				i++;
			}
		}
	}

	// Recompute bounding radii and rotational inertia after sphere adjustments
	for (i32 p = 0; p < np; p++) {
		f32 rmax  = fr->rp[p];
		f32 r2sum = 0.0f;
		i32 skp   = fr->sk[p];
		for (i32 i = 0; i < skp; i++) {
			f32 *l  = fr->lp + (p * FRACTURE_K + i) * 3;
			f32  l2 = l[0] * l[0] + l[1] * l[1] + l[2] * l[2];
			r2sum += l2;
			rmax = fmaxf(rmax, sqrtf(l2) + fr->rp[p]);
		}
		for (i32 i = fr->gs[p]; i < fr->gs[p + 1]; i++) {
			f32 *g = fr->lg + i * 3;
			rmax   = fmaxf(rmax, sqrtf(g[0] * g[0] + g[1] * g[1] + g[2] * g[2]));
		}
		fr->rad[p] = rmax;
		f32 mass   = 1.0f / fmaxf(fr->im[p], 1e-9f);
		fr->ii[p]  = 1.0f / fmaxf(mass * (r2sum / fmaxf((f32)skp, 1.0f) + 0.4f * fr->rp[p] * fr->rp[p] + 0.05f * rmax * rmax), 1e-6f);
	}

	free(orig_r);
	free(prs);
}

static mesh_fracture_t *mesh_fracture_create_solid(mesh_geo_t *in, mesh_fracture_t *fr, i32 np_req) {
	i32  nv  = in->vertex_count;
	i32  nt  = in->index_count / 3;
	f32 *ip  = in->pos;
	f32 *inn = in->nor;
	f32 *it  = in->tex;
	u32 *ii  = in->ind;

	f32 hx       = fmaxf(fr->bmax[0] - fr->bmin[0], 0.001f);
	f32 hy       = fmaxf(fr->bmax[1] - fr->bmin[1], 0.001f);
	f32 hz       = fmaxf(fr->bmax[2] - fr->bmin[2], 0.001f);
	f32 scale    = cbrtf(hx * hy * hz);
	f32 avg_cell = scale / cbrtf((f32)math_max(np_req, 1));

	// 1. Detect connected components by welding coincident vertex positions
	fr_weld_t *wl = malloc(sizeof(fr_weld_t) * nv);
	for (i32 i = 0; i < nv; i++) {
		wl[i].pos[0] = ip[i * 3];
		wl[i].pos[1] = ip[i * 3 + 1];
		wl[i].pos[2] = ip[i * 3 + 2];
		wl[i].orig   = i;
	}
	qsort(wl, nv, sizeof(fr_weld_t), fr_weld_cmp);
	i32 *vrep = malloc(sizeof(i32) * nv);
	i32  nrep = 0;
	for (i32 i = 0; i < nv; i++) {
		if (i == 0 || fr_weld_cmp(&wl[i - 1], &wl[i]) != 0) {
			nrep++;
		}
		vrep[wl[i].orig] = nrep - 1;
	}
	free(wl);

	i32 *uf = malloc(sizeof(i32) * nrep);
	for (i32 i = 0; i < nrep; i++) {
		uf[i] = i;
	}
	for (i32 t = 0; t < nt; t++) {
		i32 r0 = vrep[ii[t * 3]];
		i32 r1 = vrep[ii[t * 3 + 1]];
		i32 r2 = vrep[ii[t * 3 + 2]];
		fr_uf_union(uf, r0, r1);
		fr_uf_union(uf, r0, r2);
	}
	i32 *comp_map = malloc(sizeof(i32) * nrep);
	for (i32 i = 0; i < nrep; i++) {
		comp_map[i] = -1;
	}
	i32  ncomp = 0;
	i32 *tcomp = malloc(sizeof(i32) * nt);
	for (i32 t = 0; t < nt; t++) {
		i32 r = fr_uf_find(uf, vrep[ii[t * 3]]);
		if (comp_map[r] < 0) {
			comp_map[r] = ncomp++;
		}
		tcomp[t] = comp_map[r];
	}
	free(vrep);
	free(uf);
	free(comp_map);

	// Group triangles by component + compute component AABBs
	i32 *comp_start = calloc(ncomp + 1, sizeof(i32));
	for (i32 t = 0; t < nt; t++) {
		comp_start[tcomp[t] + 1]++;
	}
	for (i32 c = 0; c < ncomp; c++) {
		comp_start[c + 1] += comp_start[c];
	}
	i32 *comp_tris = malloc(sizeof(i32) * nt);
	i32 *comp_fill = calloc(ncomp, sizeof(i32));
	for (i32 t = 0; t < nt; t++) {
		i32 c                                     = tcomp[t];
		comp_tris[comp_start[c] + comp_fill[c]++] = t;
	}
	free(comp_fill);
	free(tcomp);

	// 2. Multi-scale Voronoi seed placement
	f32 *ta   = malloc(sizeof(f32) * nt);
	f32 *ca   = malloc(sizeof(f32) * nt);
	f32  totw = 0.0f;
	for (i32 t = 0; t < nt; t++) {
		f32 *a     = ip + ii[t * 3] * 3;
		f32 *b     = ip + ii[t * 3 + 1] * 3;
		f32 *c     = ip + ii[t * 3 + 2] * 3;
		f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
		f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
		f32  cx    = e1[1] * e2[2] - e1[2] * e2[1];
		f32  cy    = e1[2] * e2[0] - e1[0] * e2[2];
		f32  cz    = e1[0] * e2[1] - e1[1] * e2[0];
		f32  ar    = sqrtf(cx * cx + cy * cy + cz * cz) * 0.5f;
		f32  zc    = (a[2] + b[2] + c[2]) / 3.0f;
		f32  zn    = fminf(fmaxf((zc - fr->bmin[2]) / hz, 0.0f), 1.0f);
		f32  w     = ar;
		if (fr->collapse == FRACTURE_COLLAPSE_BOTTOM) {
			// Grade density: dense smaller blocks in lower/crush zone, larger cracked structural blocks up top
			w *= (0.20f + 2.8f * powf(1.0f - zn, 1.85f));
		}
		else if (fr->collapse == FRACTURE_COLLAPSE_TOP) {
			w *= (0.35f + 1.4f * zn);
		}
		ta[t] = w;
		totw += w;
		ca[t] = totw;
	}
	if (totw < 1e-9f) {
		totw = 1.0f;
	}

	i32  nseeds  = np_req;
	f32 *sd_w    = malloc(sizeof(f32) * nseeds * 3); // World-space seeds
	i32  n_main  = fr->collapse == FRACTURE_COLLAPSE_BOTTOM ? (nseeds * 78) / 100 : nseeds;
	i32  n_clust = nseeds - n_main;

	// Main graded seeds
	for (i32 p = 0; p < n_main; p++) {
		f32 r  = fracture_rnd(fr, p * 3.17f + 1.0f) * totw;
		i32 lo = 0, hi = nt - 1;
		while (lo < hi) {
			i32 mid = (lo + hi) / 2;
			if (ca[mid] < r) {
				lo = mid + 1;
			}
			else {
				hi = mid;
			}
		}
		f32 u = fracture_rnd(fr, p * 5.53f + 11.0f);
		f32 w = fracture_rnd(fr, p * 2.47f + 12.0f);
		if (u + w > 1.0f) {
			u = 1.0f - u;
			w = 1.0f - w;
		}
		f32 *a  = ip + ii[lo * 3] * 3;
		f32 *b  = ip + ii[lo * 3 + 1] * 3;
		f32 *c  = ip + ii[lo * 3 + 2] * 3;
		f32 *na = inn + ii[lo * 3] * 3;
		f32  dp = avg_cell * (0.04f + 0.14f * fracture_rnd(fr, p * 8.19f + 13.0f));
		for (i32 k = 0; k < 3; k++) {
			sd_w[p * 3 + k] = a[k] + (b[k] - a[k]) * u + (c[k] - a[k]) * w - na[k] * dp;
		}
	}
	// Localized crush-zone fine clusters (for realistic shattered pockets at base & column joints)
	if (n_clust > 0) {
		i32 centers = math_max(4, math_min(16, n_clust / 6));
		for (i32 p = 0; p < n_clust; p++) {
			i32 ci  = p % centers;
			i32 src = (i32)(fracture_rnd(fr, ci * 19.37f + 71.0f) * n_main);
			if (src >= n_main) {
				src = n_main - 1;
			}
			// Pick a lower-half seed as cluster anchor
			for (i32 tries = 0; tries < 8; tries++) {
				f32 zn = (sd_w[src * 3 + 2] - fr->bmin[2]) / hz;
				if (zn < 0.48f) {
					break;
				}
				src = (src + 17) % n_main;
			}
			f32 rad           = avg_cell * (0.18f + 0.32f * fracture_rnd(fr, p * 6.41f + 31.0f));
			f32 ang           = fracture_rnd(fr, p * 9.73f + 41.0f) * 6.28318f;
			f32 zj            = (fracture_rnd(fr, p * 4.29f + 51.0f) - 0.5f) * rad * 1.1f;
			i32 idx           = n_main + p;
			sd_w[idx * 3]     = sd_w[src * 3] + cosf(ang) * rad;
			sd_w[idx * 3 + 1] = sd_w[src * 3 + 1] + sinf(ang) * rad;
			sd_w[idx * 3 + 2] = sd_w[src * 3 + 2] + zj;
		}
	}
	free(ta);
	free(ca);

	// 3. Set up invertible 3-octave 3D jagged concrete fracture warp
	fracture_warp_t warp;
	warp.seed   = (i32)(fr->seed * 131.0f) + 7;
	warp.active = fr->roughness > 0.005f;
	f32 rgh     = fminf(fmaxf(fr->roughness, 0.0f), 1.0f);
	warp.freq1  = 2.2f / fmaxf(avg_cell, 0.02f);
	warp.amp1   = rgh * 0.135f * avg_cell;
	warp.freq2  = 5.4f / fmaxf(avg_cell, 0.02f);
	warp.amp2   = rgh * 0.042f * avg_cell;
	warp.freq3  = 11.5f / fmaxf(avg_cell, 0.02f);
	warp.amp3   = rgh * 0.014f * avg_cell;
	// Enforce Lipschitz safety (< 0.46) for guaranteed exact inversion
	f32 lip = warp.freq1 * warp.amp1 + warp.freq2 * warp.amp2 + warp.freq3 * warp.amp3;
	if (lip > 0.45f) {
		f32 s = 0.45f / lip;
		warp.amp1 *= s;
		warp.amp2 *= s;
		warp.amp3 *= s;
	}

	// Warp Voronoi seeds into warped space
	f32 *sd_q = malloc(sizeof(f32) * nseeds * 3);
	for (i32 p = 0; p < nseeds; p++) {
		fracture_warp_fwd(&warp, sd_w + p * 3, sd_q + p * 3);
	}

	// 4. Clip each component by nearby Voronoi cells
	i32        chunk_cap   = math_max(nseeds * 2, 256);
	i32        chunk_cnt   = 0;
	fr_mesh_t *chunks      = calloc(chunk_cap, sizeof(fr_mesh_t));
	f32       *chunk_c     = malloc(sizeof(f32) * chunk_cap * 4); // xyz centroid, volume
	f32        max_edge    = fmaxf(avg_cell * 0.48f, hz * 0.032f);
	f32        min_cap_sub = warp.active ? (avg_cell * avg_cell * 0.09f) : 0.0f;

	fr_nbr_t *nbrs      = malloc(sizeof(fr_nbr_t) * nseeds);
	fr_mesh_t comp_mesh = {0}, work = {0}, scratch = {0};

	for (i32 ci = 0; ci < ncomp; ci++) {
		i32 t0 = comp_start[ci], t1 = comp_start[ci + 1];
		if (t1 <= t0) {
			continue;
		}
		comp_mesh.count = 0;
		for (i32 j = t0; j < t1; j++) {
			i32      t  = comp_tris[j];
			fr_tri_t tr = {0};
			for (i32 k = 0; k < 3; k++) {
				i32 v = ii[t * 3 + k];
				memcpy(tr.v[k].pos, ip + v * 3, sizeof(f32) * 3);
				memcpy(tr.v[k].nor, inn + v * 3, sizeof(f32) * 3);
				memcpy(tr.v[k].tex, it + v * 2, sizeof(f32) * 2);
				tr.v[k].interior = 0;
			}
			fr_mesh_push(&comp_mesh, &tr);
		}
		// Subdivide long edges so warped crack lines follow jagged paths cleanly across flat walls
		if (warp.active) {
			fracture_subdivide_long(&comp_mesh, max_edge, 4096);
		}
		// Warp component vertices to q-space & find component AABB in q-space
		f32 cmin[3] = {1e9f, 1e9f, 1e9f};
		f32 cmax[3] = {-1e9f, -1e9f, -1e9f};
		for (i32 j = 0; j < comp_mesh.count; j++) {
			for (i32 k = 0; k < 3; k++) {
				f32 q[3];
				fracture_warp_fwd(&warp, comp_mesh.data[j].v[k].pos, q);
				memcpy(comp_mesh.data[j].v[k].pos, q, sizeof(f32) * 3);
				for (i32 a = 0; a < 3; a++) {
					if (q[a] < cmin[a]) {
						cmin[a] = q[a];
					}
					if (q[a] > cmax[a]) {
						cmax[a] = q[a];
					}
				}
			}
		}
		f32 cpad  = avg_cell * 1.45f;
		f32 cdiag = sqrtf((cmax[0] - cmin[0]) * (cmax[0] - cmin[0]) + (cmax[1] - cmin[1]) * (cmax[1] - cmin[1]) + (cmax[2] - cmin[2]) * (cmax[2] - cmin[2]));

		// Find candidate seeds whose Voronoi cell could intersect this component
		for (i32 p = 0; p < nseeds; p++) {
			f32 *sp = sd_q + p * 3;
			// Quick AABB distance check to nearest point on component AABB
			f32 nx = fminf(fmaxf(sp[0], cmin[0]), cmax[0]);
			f32 ny = fminf(fmaxf(sp[1], cmin[1]), cmax[1]);
			f32 nz = fminf(fmaxf(sp[2], cmin[2]), cmax[2]);
			f32 dx = sp[0] - nx, dy = sp[1] - ny, dz = sp[2] - nz;
			f32 d2_box = dx * dx + dy * dy + dz * dz;
			if (d2_box > cpad * cpad && nseeds > 8) {
				// Double-check if another seed is closer to the nearest AABB point
				bool closer = false;
				for (i32 q = 0; q < nseeds; q++) {
					if (q == p) {
						continue;
					}
					f32 qx = sd_q[q * 3] - nx, qy = sd_q[q * 3 + 1] - ny, qz = sd_q[q * 3 + 2] - nz;
					if (qx * qx + qy * qy + qz * qz < d2_box * 0.25f) {
						closer = true;
						break;
					}
				}
				if (closer) {
					continue;
				}
			}

			// Copy component mesh into work
			if (work.cap < comp_mesh.count) {
				work.cap  = comp_mesh.count + 64;
				work.data = realloc(work.data, sizeof(fr_tri_t) * work.cap);
			}
			memcpy(work.data, comp_mesh.data, sizeof(fr_tri_t) * comp_mesh.count);
			work.count = comp_mesh.count;

			// Sort other seeds by distance to sp
			i32 nn = 0;
			for (i32 q = 0; q < nseeds; q++) {
				if (q == p) {
					continue;
				}
				f32 ex = sd_q[q * 3] - sp[0], ey = sd_q[q * 3 + 1] - sp[1], ez = sd_q[q * 3 + 2] - sp[2];
				f32 d2 = ex * ex + ey * ey + ez * ez;
				if (d2 > 1e-10f) {
					nbrs[nn].idx = q;
					nbrs[nn].d2  = d2;
					nn++;
				}
			}
			qsort(nbrs, nn, sizeof(fr_nbr_t), fr_nbr_cmp);

			// Initial max distance from sp to component
			f32 rmax = sqrtf(d2_box) + cdiag;
			for (i32 ni = 0; ni < nn && work.count > 0; ni++) {
				f32 dist = sqrtf(nbrs[ni].d2);
				if (dist > 2.0f * rmax + 1e-4f) {
					break; // Exact Voronoi early exit!
				}
				i32  q      = nbrs[ni].idx;
				f32 *sq     = sd_q + q * 3;
				f32  n[3]   = {(sq[0] - sp[0]) / dist, (sq[1] - sp[1]) / dist, (sq[2] - sp[2]) / dist};
				f32  mid[3] = {(sp[0] + sq[0]) * 0.5f, (sp[1] + sq[1]) * 0.5f, (sp[2] + sq[2]) * 0.5f};
				f32  d      = n[0] * mid[0] + n[1] * mid[1] + n[2] * mid[2];
				u32  a_id   = (u32)(p < q ? p : q);
				u32  b_id   = (u32)(p < q ? q : p);
				u32  ckey   = a_id * 73856093u ^ b_id * 19349663u;
				i32  prev_c = work.count;
				fracture_clip_halfspace(&work, &scratch, n, d, ckey, min_cap_sub);
				if (work.count > 0 && work.count != prev_c) {
					f32 nr2 = 0.0f;
					for (i32 ti = 0; ti < work.count; ti++) {
						for (i32 k = 0; k < 3; k++) {
							f32 *vp = work.data[ti].v[k].pos;
							f32  vx = vp[0] - sp[0], vy = vp[1] - sp[1], vz = vp[2] - sp[2];
							f32  l2 = vx * vx + vy * vy + vz * vz;
							if (l2 > nr2) {
								nr2 = l2;
							}
						}
					}
					rmax = sqrtf(nr2);
				}
			}

			if (work.count < 4) {
				continue; // Degenerate/empty slice
			}

			// Unwarp chunk vertices back to world space & add subtle lock-and-key rocky concrete relief on interior cap vertices
			f32 relief_amp = rgh * 0.032f * avg_cell;
			f32 relief_frq = 8.5f / fmaxf(avg_cell, 0.02f);
			for (i32 ti = 0; ti < work.count; ti++) {
				fr_tri_t *tr = &work.data[ti];
				for (i32 k = 0; k < 3; k++) {
					f32 wp[3];
					fracture_warp_inv(&warp, tr->v[k].pos, wp);
					if (tr->is_cap && tr->v[k].interior && relief_amp > 1e-5f) {
						// Deterministic canonical displacement keyed by pair so mating faces lock together
						f32 hval = fracture_noise3(wp[0] * relief_frq, wp[1] * relief_frq, wp[2] * relief_frq, (i32)(tr->cap_key & 0xffffu));
						// Canonical direction sign (choose sign by largest axis of cap_n so opposite normals match!)
						f32 cn[3] = {tr->cap_n[0], tr->cap_n[1], tr->cap_n[2]};
						f32 sgn   = (fabsf(cn[0]) >= fabsf(cn[1]) && fabsf(cn[0]) >= fabsf(cn[2])) ? (cn[0] >= 0.0f ? 1.0f : -1.0f)
						            : (fabsf(cn[1]) >= fabsf(cn[2]))                               ? (cn[1] >= 0.0f ? 1.0f : -1.0f)
						                                                                           : (cn[2] >= 0.0f ? 1.0f : -1.0f);
						f32 disp  = hval * relief_amp * sgn;
						wp[0] += cn[0] * disp;
						wp[1] += cn[1] * disp;
						wp[2] += cn[2] * disp;
					}
					memcpy(tr->v[k].pos, wp, sizeof(f32) * 3);
				}
				if (tr->is_cap) {
					// Crisp flat chiseled normal on fracture faces
					f32 *a     = tr->v[0].pos;
					f32 *b     = tr->v[1].pos;
					f32 *c     = tr->v[2].pos;
					f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
					f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
					f32  nx = e1[1] * e2[2] - e1[2] * e2[1], ny = e1[2] * e2[0] - e1[0] * e2[2], nz = e1[0] * e2[1] - e1[1] * e2[0];
					f32  nl = sqrtf(nx * nx + ny * ny + nz * nz);
					if (nl > 1e-8f) {
						nx /= nl;
						ny /= nl;
						nz /= nl;
						for (i32 k = 0; k < 3; k++) {
							tr->v[k].nor[0] = nx;
							tr->v[k].nor[1] = ny;
							tr->v[k].nor[2] = nz;
						}
					}
				}
			}

			// Compute solid volume & center of mass via signed tetrahedra (relative to first vertex for precision)
			f32 ref[3];
			memcpy(ref, work.data[0].v[0].pos, sizeof(f32) * 3);
			f32 vol    = 0.0f;
			f32 com[3] = {0, 0, 0};
			for (i32 ti = 0; ti < work.count; ti++) {
				f32 a[3], b[3], c[3];
				for (i32 k = 0; k < 3; k++) {
					a[k] = work.data[ti].v[0].pos[k] - ref[k];
					b[k] = work.data[ti].v[1].pos[k] - ref[k];
					c[k] = work.data[ti].v[2].pos[k] - ref[k];
				}
				f32 v6 = a[0] * (b[1] * c[2] - b[2] * c[1]) + a[1] * (b[2] * c[0] - b[0] * c[2]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
				vol += v6;
				com[0] += v6 * (a[0] + b[0] + c[0]);
				com[1] += v6 * (a[1] + b[1] + c[1]);
				com[2] += v6 * (a[2] + b[2] + c[2]);
			}
			vol /= 6.0f;
			if (fabsf(vol) < 1e-8f) {
				// Fallback to area-weighted centroid
				f32 aw = 0.0f;
				com[0] = com[1] = com[2] = 0.0f;
				for (i32 ti = 0; ti < work.count; ti++) {
					f32 *a = work.data[ti].v[0].pos, *b = work.data[ti].v[1].pos, *c = work.data[ti].v[2].pos;
					f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
					f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
					f32  cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
					f32  ar = 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
					aw += ar;
					com[0] += ar * (a[0] + b[0] + c[0]) / 3.0f;
					com[1] += ar * (a[1] + b[1] + c[1]) / 3.0f;
					com[2] += ar * (a[2] + b[2] + c[2]) / 3.0f;
				}
				if (aw < 1e-8f) {
					continue;
				}
				com[0] /= aw;
				com[1] /= aw;
				com[2] /= aw;
				vol = aw * avg_cell * 0.1f;
			}
			else {
				com[0] = ref[0] + com[0] / (24.0f * vol);
				com[1] = ref[1] + com[1] / (24.0f * vol);
				com[2] = ref[2] + com[2] / (24.0f * vol);
				vol    = fabsf(vol);
			}

			// Store chunk
			if (chunk_cnt >= chunk_cap) {
				chunk_cap *= 2;
				chunks  = realloc(chunks, sizeof(fr_mesh_t) * chunk_cap);
				chunk_c = realloc(chunk_c, sizeof(f32) * chunk_cap * 4);
			}
			chunks[chunk_cnt].data  = malloc(sizeof(fr_tri_t) * work.count);
			chunks[chunk_cnt].count = work.count;
			chunks[chunk_cnt].cap   = work.count;
			memcpy(chunks[chunk_cnt].data, work.data, sizeof(fr_tri_t) * work.count);
			chunk_c[chunk_cnt * 4]     = com[0];
			chunk_c[chunk_cnt * 4 + 1] = com[1];
			chunk_c[chunk_cnt * 4 + 2] = com[2];
			chunk_c[chunk_cnt * 4 + 3] = vol;
			chunk_cnt++;
		}
	}

	free(comp_start);
	free(comp_tris);
	free(sd_w);
	free(sd_q);
	free(nbrs);
	free(comp_mesh.data);
	free(work.data);
	free(scratch.data);

	if (chunk_cnt == 0) {
		free(chunks);
		free(chunk_c);
		return NULL;
	}

	// 5. Compute secondary rubble / debris count (dense multi-scale concrete gravel & rubble bursts!)
	i32 np_main   = chunk_cnt;
	i32 np_debris = fr->debris > 0.01f ? (i32)fminf(fmaxf(fr->debris * np_main * 2.2f, 120.0f), 2200.0f) : 0;
	i32 np        = np_main + np_debris;
	fr->np_main   = np_main;
	fr->np        = np;

	// Count total pre-built chunk vertices and indices
	fr->cv_start = calloc(np + 1, sizeof(i32));
	fr->ci_start = calloc(np + 1, sizeof(i32));
	for (i32 p = 0; p < np_main; p++) {
		i32 nvc             = chunks[p].count * 3;
		fr->cv_start[p + 1] = fr->cv_start[p] + nvc;
		fr->ci_start[p + 1] = fr->ci_start[p] + nvc;
	}
	for (i32 d = 0; d < np_debris; d++) {
		i32 p               = np_main + d;
		fr->cv_start[p + 1] = fr->cv_start[p] + 36;
		fr->ci_start[p + 1] = fr->ci_start[p] + 36;
	}
	i32 tot_v = fr->cv_start[np];
	i32 tot_i = fr->ci_start[np];
	fr->cpos  = malloc(sizeof(f32) * tot_v * 3);
	fr->cnor  = malloc(sizeof(f32) * tot_v * 3);
	fr->ctex  = malloc(sizeof(f32) * tot_v * 2);
	fr->cind  = malloc(sizeof(u32) * tot_i);
	fr->pc    = calloc(np * 4, sizeof(f32));
	fr->lp    = calloc(np * FRACTURE_K * 3, sizeof(f32));
	fr->sk    = malloc(np);
	fr->rp    = malloc(sizeof(f32) * np);
	fr->rad   = malloc(sizeof(f32) * np);
	fr->im    = malloc(sizeof(f32) * np);
	fr->ii    = malloc(sizeof(f32) * np);
	fr->gs    = calloc(np + 1, sizeof(i32));
	fr->lg    = malloc(sizeof(f32) * (np_main * 16 + np_debris * 6 + 1) * 3);

	// Copy main structural chunks into chunk-local buffers + build collision spheres & ground points
	i32 ng = 0;
	for (i32 p = 0; p < np_main; p++) {
		f32 com[3] = {chunk_c[p * 4], chunk_c[p * 4 + 1], chunk_c[p * 4 + 2]};
		f32 vol    = fmaxf(chunk_c[p * 4 + 3], 1e-6f);
		memcpy(fr->pc + p * 4, chunk_c + p * 4, sizeof(f32) * 4);
		i32 vb        = fr->cv_start[p];
		i32 ntc       = chunks[p].count;
		i32 nvc       = ntc * 3;
		f32 rmax      = 0.0f;
		f32 surf_area = 0.0f;
		f32 bmn[3] = {1e9f, 1e9f, 1e9f}, bmx[3] = {-1e9f, -1e9f, -1e9f};
		for (i32 ti = 0; ti < ntc; ti++) {
			fr_tri_t *tr = &chunks[p].data[ti];
			f32      *pa = tr->v[0].pos, *pb = tr->v[1].pos, *pc = tr->v[2].pos;
			f32       e1[3] = {pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]};
			f32       e2[3] = {pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]};
			f32       cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
			surf_area += 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
			for (i32 k = 0; k < 3; k++) {
				i32 vi               = vb + ti * 3 + k;
				f32 lx               = tr->v[k].pos[0] - com[0];
				f32 ly               = tr->v[k].pos[1] - com[1];
				f32 lz               = tr->v[k].pos[2] - com[2];
				fr->cpos[vi * 3]     = lx;
				fr->cpos[vi * 3 + 1] = ly;
				fr->cpos[vi * 3 + 2] = lz;
				fr->cnor[vi * 3]     = tr->v[k].nor[0];
				fr->cnor[vi * 3 + 1] = tr->v[k].nor[1];
				fr->cnor[vi * 3 + 2] = tr->v[k].nor[2];
				fr->ctex[vi * 2]     = tr->v[k].tex[0];
				fr->ctex[vi * 2 + 1] = tr->v[k].tex[1];
				fr->cind[vi]         = (u32)(ti * 3 + k);
				f32 d                = sqrtf(lx * lx + ly * ly + lz * lz);
				if (d > rmax) {
					rmax = d;
				}
				bmn[0] = fminf(bmn[0], lx);
				bmn[1] = fminf(bmn[1], ly);
				bmn[2] = fminf(bmn[2], lz);
				bmx[0] = fmaxf(bmx[0], lx);
				bmx[1] = fmaxf(bmx[1], ly);
				bmx[2] = fmaxf(bmx[2], lz);
			}
		}

		// Collision spheres (FRACTURE_K_SOLID via farthest-point sampling, sized to chunk volume/thickness)
		f32 ex = bmx[0] - bmn[0], ey = bmx[1] - bmn[1], ez = bmx[2] - bmn[2];
		f32 min_dim = fmaxf(fminf(ex, fminf(ey, ez)), 0.008f);
		f32 thick_r = 1.5f * vol / fmaxf(surf_area, 1e-6f);
		f32 sr      = fminf(cbrtf(vol / FRACTURE_K_SOLID) * 0.52f, fminf(min_dim * 0.45f, thick_r));
		fr->rp[p]   = fmaxf(sr, 0.004f);
		fr->sk[p]   = FRACTURE_K_SOLID;
		f32 mass    = fmaxf(vol * FRACTURE_DENSITY, 0.05f);
		fr->im[p]   = 1.0f / mass;
		fr->rad[p]  = fmaxf(rmax, fr->rp[p]);

		// Farthest-point sample up to 16 extreme vertices for ground contacts + 8 inset spheres
		f32 *md = malloc(sizeof(f32) * nvc);
		for (i32 i = 0; i < nvc; i++) {
			md[i] = 1e9f;
		}
		i32 pick   = 0;
		f32 best_d = -1.0f;
		for (i32 i = 0; i < nvc; i++) {
			f32 *q = fr->cpos + (vb + i) * 3;
			f32  d = q[0] * q[0] + q[1] * q[1] + q[2] * q[2];
			if (d > best_d) {
				best_d = d;
				pick   = i;
			}
		}
		fr->gs[p]  = ng;
		f32 r2sum  = 0.0f;
		i32 ng_max = nvc < 16 ? nvc : 16;
		for (i32 s = 0; s < ng_max; s++) {
			f32 *q             = fr->cpos + (vb + pick) * 3;
			fr->lg[ng * 3]     = q[0] * fr->shrink;
			fr->lg[ng * 3 + 1] = q[1] * fr->shrink;
			fr->lg[ng * 3 + 2] = q[2] * fr->shrink;
			ng++;
			if (s < FRACTURE_K_SOLID) {
				f32  ql    = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
				f32  inset = ql > fr->rp[p] ? (ql - fr->rp[p]) / ql : 0.2f;
				f32 *l     = fr->lp + (p * FRACTURE_K + s) * 3;
				l[0]       = q[0] * inset;
				l[1]       = q[1] * inset;
				l[2]       = q[2] * inset;
				r2sum += l[0] * l[0] + l[1] * l[1] + l[2] * l[2];
			}
			f32 farthest = -1.0f;
			i32 npick    = pick;
			for (i32 i = 0; i < nvc; i++) {
				f32 *v2 = fr->cpos + (vb + i) * 3;
				f32  dx = v2[0] - q[0], dy = v2[1] - q[1], dz = v2[2] - q[2];
				f32  d2 = dx * dx + dy * dy + dz * dz;
				if (d2 < md[i]) {
					md[i] = d2;
				}
				if (md[i] > farthest) {
					farthest = md[i];
					npick    = i;
				}
			}
			pick = npick;
		}
		// Fill remaining spheres if nvc < FRACTURE_K_SOLID
		for (i32 s = ng_max; s < FRACTURE_K_SOLID; s++) {
			memset(fr->lp + (p * FRACTURE_K + s) * 3, 0, sizeof(f32) * 3);
		}
		free(md);
		fr->ii[p] = 1.0f / fmaxf(mass * (r2sum / FRACTURE_K_SOLID + 0.4f * fr->rp[p] * fr->rp[p] + 0.05f * rmax * rmax), 1e-6f);
	}
	fr->gs[np_main] = ng;
	fracture_resolve_rest_overlaps(fr);

	// Build perimeter-biased multi-scale rubble/debris cascades along exterior crush seams & base pockets
	if (np_debris > 0) {
		fr->dparent = malloc(sizeof(i32) * np_debris);
		fr->doff    = malloc(sizeof(f32) * np_debris * 3);
		f32 *pw     = malloc(sizeof(f32) * np_main);
		f32  ptw    = 0.0f;
		for (i32 p = 0; p < np_main; p++) {
			f32 zn    = fminf(fmaxf((fr->pc[p * 4 + 2] - fr->bmin[2]) / hz, 0.0f), 1.0f);
			f32 perx  = fabsf(fr->pc[p * 4] - fr->mcx) / fmaxf(hx * 0.5f, 0.01f);
			f32 pery  = fabsf(fr->pc[p * 4 + 1] - fr->mcy) / fmaxf(hy * 0.5f, 0.01f);
			f32 perim = fmaxf(perx, pery);
			// Strongly bias toward exterior facade chunks so gravel cascades visibly along the crush rim & rubble face!
			f32 pw_ext = perim > 0.62f ? (0.4f + 4.5f * powf(perim, 3.0f)) : 0.08f;
			f32 w      = pw_ext * (fr->collapse == FRACTURE_COLLAPSE_BOTTOM ? (0.18f + 2.8f * powf(1.0f - zn, 1.5f)) : 1.0f);
			ptw += w;
			pw[p] = ptw;
		}
		// Spawn debris in tight organic bursts of 4-5 fragments per fracture seam!
		i32 burst_par   = 0;
		f32 burst_pt[3] = {0, 0, 0};
		for (i32 d = 0; d < np_debris; d++) {
			i32 p = np_main + d;
			if (d % 5 == 0) {
				f32 r  = fracture_rnd(fr, d * 5.13f + 301.0f) * ptw;
				i32 lo = 0, hi = np_main - 1;
				while (lo < hi) {
					i32 mid = (lo + hi) / 2;
					if (pw[mid] < r) {
						lo = mid + 1;
					}
					else {
						hi = mid;
					}
				}
				burst_par = lo;
				i32 ntc   = chunks[burst_par].count;
				i32 ti    = (i32)(fracture_rnd(fr, d * 9.31f + 307.0f) * ntc) % ntc;
				for (i32 tries = 0; tries < 6; tries++) {
					if (chunks[burst_par].data[ti].is_cap) {
						break;
					}
					ti = (ti + 7) % ntc;
				}
				fr_tri_t *tr = &chunks[burst_par].data[ti];
				burst_pt[0]  = (tr->v[0].pos[0] + tr->v[1].pos[0] + tr->v[2].pos[0]) / 3.0f;
				burst_pt[1]  = (tr->v[0].pos[1] + tr->v[1].pos[1] + tr->v[2].pos[1]) / 3.0f;
				burst_pt[2]  = (tr->v[0].pos[2] + tr->v[1].pos[2] + tr->v[2].pos[2]) / 3.0f;
			}
			i32 par        = burst_par;
			fr->dparent[d] = par;
			// Small local jitter around the burst seam point
			f32 jrad            = avg_cell * 0.22f;
			f32 px              = burst_pt[0] + (fracture_rnd(fr, d * 3.7f + 1.0f) - 0.5f) * jrad;
			f32 py              = burst_pt[1] + (fracture_rnd(fr, d * 6.1f + 2.0f) - 0.5f) * jrad;
			f32 pz              = burst_pt[2] + (fracture_rnd(fr, d * 8.9f + 3.0f) - 0.5f) * jrad;
			fr->doff[d * 3]     = px - fr->pc[par * 4];
			fr->doff[d * 3 + 1] = py - fr->pc[par * 4 + 1];
			fr->doff[d * 3 + 2] = pz - fr->pc[par * 4 + 2];
			fr->pc[p * 4]       = px;
			fr->pc[p * 4 + 1]   = py;
			fr->pc[p * 4 + 2]   = pz;

			// Multi-scale pebble-to-brick debris sizing: 45% fine pebbles/gravel, 35% small chunks, 20% chunky angular rubble
			f32 u   = fracture_rnd(fr, d * 11.7f + 313.0f);
			f32 rad = u < 0.45f   ? avg_cell * (0.034f + 0.044f * (u / 0.45f))
			          : u < 0.80f ? avg_cell * (0.078f + 0.062f * ((u - 0.45f) / 0.35f))
			                      : avg_cell * (0.140f + 0.120f * ((u - 0.80f) / 0.20f));
			i32 vb  = fr->cv_start[p];
			i32 onv, oni;
			fr_build_debris_shard(fr, d + 1000, rad, fr->cpos + vb * 3, fr->cnor + vb * 3, fr->ctex + vb * 2, fr->cind + fr->ci_start[p], &onv, &oni);

			f32 vol           = 4.188f * rad * rad * rad * 0.55f;
			f32 mass          = fmaxf(vol * FRACTURE_DENSITY, 0.01f);
			fr->pc[p * 4 + 3] = vol;
			fr->sk[p]         = 1;
			fr->rp[p]         = rad * 0.76f;
			fr->rad[p]        = rad * 1.15f;
			fr->im[p]         = 1.0f / mass;
			fr->ii[p]         = 1.0f / fmaxf(0.4f * mass * rad * rad, 1e-6f);
			fr->gs[p]         = ng;
			// 6 cardinal surface ground points
			f32 gpts[6][3] = {{rad * 0.8f, 0, 0}, {-rad * 0.8f, 0, 0}, {0, rad * 0.8f, 0}, {0, -rad * 0.8f, 0}, {0, 0, rad * 0.65f}, {0, 0, -rad * 0.65f}};
			for (i32 k = 0; k < 6; k++) {
				fr->lg[ng * 3]     = gpts[k][0];
				fr->lg[ng * 3 + 1] = gpts[k][1];
				fr->lg[ng * 3 + 2] = gpts[k][2];
				ng++;
			}
		}
		free(pw);
	}
	fr->gs[np] = ng;

	for (i32 p = 0; p < np_main; p++) {
		free(chunks[p].data);
	}
	free(chunks);
	free(chunk_c);

	// 6. Initialize state, release schedule, and pre-crack vectors
	fr->st        = calloc(np * FRACTURE_BS, sizeof(f32));
	fr->t0        = malloc(sizeof(f32) * np);
	fr->crack_dir = malloc(sizeof(f32) * np_main * 6);
	f32 sh        = fmaxf(fr->shift, 0.0f);
	f32 s01       = fminf(sh, 1.0f);
	if (sh > 0.0f) {
		f32 rad        = fr->dir * (3.14159265f / 180.0f);
		fr->lean_ax[0] = -sinf(rad);
		fr->lean_ax[1] = cosf(rad);
	}
	else {
		f32 lean_a     = fracture_rnd(fr, 91.7f) * 6.28318f;
		fr->lean_ax[0] = cosf(lean_a);
		fr->lean_ax[1] = sinf(lean_a);
	}
	// Asymmetry direction perpendicular to lean axis so target side yields earlier
	f32 asym_x = -fr->lean_ax[1];
	f32 asym_y = fr->lean_ax[0];
	f32 dir_x  = fr->lean_ax[1];
	f32 dir_y  = -fr->lean_ax[0];
	f32 max_r  = fmaxf(sqrtf(hx * hx + hy * hy) * 0.5f, 0.01f);

	for (i32 p = 0; p < np_main; p++) {
		f32 *s = fr->st + p * FRACTURE_BS;
		s[0]   = fr->pc[p * 4];
		s[1]   = fr->pc[p * 4 + 1];
		s[2]   = fr->pc[p * 4 + 2];
		s[6]   = 1.0f;
		f32 zn = fminf(fmaxf((fr->pc[p * 4 + 2] - fr->bmin[2]) / hz, 0.0f), 1.0f);
		f32 ox = fr->pc[p * 4] - fr->mcx, oy = fr->pc[p * 4 + 1] - fr->mcy;
		f32 ol  = fmaxf(sqrtf(ox * ox + oy * oy), 0.0001f);
		f32 lat = 0.5f + 0.5f * ((ox * asym_x + oy * asym_y) / max_r);
		lat     = fminf(fmaxf(lat, 0.0f), 1.0f);
		if (fr->collapse == FRACTURE_COLLAPSE_IMPACT) {
			fr->t0[p] = 1e9f;
		}
		else if (fr->collapse == FRACTURE_COLLAPSE_BOTTOM) {
			// Bottom-up progressive crush: columns/base fail first, upper stories last
			f32 wz    = 0.72f - 0.30f * s01;
			f32 wlat  = 0.16f + 0.32f * s01;
			f32 wrnd  = 0.12f - 0.02f * s01;
			fr->t0[p] = fr->start + fr->spread * (wz * powf(zn, 0.85f) + wlat * lat + wrnd * fracture_rnd(fr, p * 5.31f + 2.0f));
		}
		else if (fr->collapse == FRACTURE_COLLAPSE_RADIAL) {
			f32 rn    = fminf(ol / max_r, 1.0f);
			f32 wr    = 0.75f - 0.30f * s01;
			f32 wlat  = 0.35f * s01;
			f32 wrnd  = 0.25f - 0.05f * s01;
			fr->t0[p] = fr->start + fr->spread * (wr * rn + wlat * lat + wrnd * fracture_rnd(fr, p * 5.31f + 2.0f));
		}
		else {
			f32 wz    = 0.65f - 0.25f * s01;
			f32 wlat  = 0.35f * s01;
			f32 wrnd  = 0.35f - 0.10f * s01;
			fr->t0[p] = fr->start + fr->spread * (wrnd * fracture_rnd(fr, p * 5.31f + 2.0f) + wz * (1.0f - zn) + wlat * lat);
		}
		// Pre-crack outward/downward opening direction & micro-tilt axis
		f32 *cd = fr->crack_dir + p * 6;
		f32  cx = (ox / ol) * (1.0f - s01) + dir_x * s01;
		f32  cy = (oy / ol) * (1.0f - s01) + dir_y * s01;
		cd[0]   = cx * (0.4f + 0.6f * fracture_rnd(fr, p * 2.7f + 5.0f)) + (fracture_rnd(fr, p * 6.3f + 1.0f) - 0.5f) * 0.4f * (1.0f - 0.5f * s01);
		cd[1]   = cy * (0.4f + 0.6f * fracture_rnd(fr, p * 4.1f + 6.0f)) + (fracture_rnd(fr, p * 8.9f + 2.0f) - 0.5f) * 0.4f * (1.0f - 0.5f * s01);
		cd[2]   = -(0.3f + 0.7f * fracture_rnd(fr, p * 3.9f + 7.0f));
		f32 ax  = fracture_rnd(fr, p * 7.1f + 8.0f) - 0.5f;
		f32 ay  = fracture_rnd(fr, p * 5.9f + 9.0f) - 0.5f;
		f32 az  = (fracture_rnd(fr, p * 3.3f + 10.0f) - 0.5f) * 0.5f;
		f32 al  = fmaxf(sqrtf(ax * ax + ay * ay + az * az), 1e-5f);
		cd[3]   = ax / al;
		cd[4]   = ay / al;
		cd[5]   = az / al;
	}
	for (i32 d = 0; d < np_debris; d++) {
		i32  p   = np_main + d;
		i32  par = fr->dparent[d];
		f32 *s   = fr->st + p * FRACTURE_BS;
		s[0]     = fr->pc[p * 4];
		s[1]     = fr->pc[p * 4 + 1];
		s[2]     = fr->pc[p * 4 + 2];
		s[6]     = 1.0f;
		// Debris pours & trickles out continuously as the parent seam cracks and crushes!
		if (fr->collapse == FRACTURE_COLLAPSE_IMPACT) {
			fr->t0[p] = 1e9f;
		}
		else {
			f32 jitter = (d % 5 >= 3) ? (2.0f + fracture_rnd(fr, d * 4.71f + 17.0f) * 14.0f) : ((fracture_rnd(fr, d * 4.71f + 17.0f) - 0.35f) * 8.0f);
			fr->t0[p]  = fmaxf(fr->start, fr->t0[par] + jitter);
		}
	}
	return fr;
}

typedef struct {
	i32 q[3];
	i32 orig;
} fr_qweld_t;

static int fr_qweld_cmp(const void *pa, const void *pb) {
	const fr_qweld_t *a = (const fr_qweld_t *)pa;
	const fr_qweld_t *b = (const fr_qweld_t *)pb;
	for (i32 k = 0; k < 3; k++) {
		if (a->q[k] != b->q[k]) {
			return a->q[k] < b->q[k] ? -1 : 1;
		}
	}
	return 0;
}

typedef struct {
	u64 key;
	i32 tri;
	u8  edge;
} fr_edge_t;

static int fr_edge_cmp(const void *pa, const void *pb) {
	u64 a = ((const fr_edge_t *)pa)->key;
	u64 b = ((const fr_edge_t *)pb)->key;
	return a < b ? -1 : a > b ? 1 : 0;
}

static mesh_fracture_t *mesh_fracture_create_shell(mesh_geo_t *in, mesh_fracture_t *fr, i32 np_req, f32 thick) {
	i32  nv  = in->vertex_count;
	i32  nt  = in->index_count / 3;
	f32 *ip  = in->pos;
	f32 *inn = in->nor;
	f32 *it  = in->tex;
	u32 *ii  = in->ind;

	f32  hx   = fmaxf(fr->bmax[0] - fr->bmin[0], 0.001f);
	f32  hy   = fmaxf(fr->bmax[1] - fr->bmin[1], 0.001f);
	f32  hz   = fmaxf(fr->bmax[2] - fr->bmin[2], 0.0001f);
	f32  mdim = fmaxf(hx, fmaxf(hy, hz));
	f32  weps = fmaxf(mdim * 1e-4f, 1e-5f);
	f32 *th   = fracture_thickness(in, thick);

	// 1. Weld coincident positions to compute smooth extrusion normals, consistent thickness, and original open boundary edges
	fr_qweld_t *wl = malloc(sizeof(fr_qweld_t) * (size_t)nv);
	for (i32 i = 0; i < nv; i++) {
		wl[i].q[0] = (i32)floorf(ip[i * 3] / weps + 0.5f);
		wl[i].q[1] = (i32)floorf(ip[i * 3 + 1] / weps + 0.5f);
		wl[i].q[2] = (i32)floorf(ip[i * 3 + 2] / weps + 0.5f);
		wl[i].orig = i;
	}
	qsort(wl, (size_t)nv, sizeof(fr_qweld_t), fr_qweld_cmp);

	i32 *vrep = malloc(sizeof(i32) * (size_t)nv);
	f32 *enor = malloc(sizeof(f32) * (size_t)nv * 3);
	f32 *wth  = malloc(sizeof(f32) * (size_t)nv);
	i32  nrep = 0;
	for (i32 i = 0; i < nv;) {
		i32 j = i + 1;
		while (j < nv && fr_qweld_cmp(&wl[i], &wl[j]) == 0) {
			j++;
		}
		for (i32 a = i; a < j; a++) {
			i32  va = wl[a].orig;
			f32 *na = inn + va * 3;
			f32  sx = 0.0f, sy = 0.0f, sz = 0.0f;
			f32  mth = th[va];
			for (i32 b = i; b < j; b++) {
				i32  vb = wl[b].orig;
				f32 *nb = inn + vb * 3;
				if (na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2] >= -0.25f) {
					sx += nb[0];
					sy += nb[1];
					sz += nb[2];
					if (th[vb] < mth) {
						mth = th[vb];
					}
				}
			}
			f32 sl = sqrtf(sx * sx + sy * sy + sz * sz);
			if (sl > 1e-5f) {
				enor[va * 3]     = sx / sl;
				enor[va * 3 + 1] = sy / sl;
				enor[va * 3 + 2] = sz / sl;
			}
			else {
				enor[va * 3]     = na[0];
				enor[va * 3 + 1] = na[1];
				enor[va * 3 + 2] = na[2];
			}
			wth[va]  = mth;
			vrep[va] = nrep;
		}
		nrep++;
		i = j;
	}
	free(wl);
	free(th);

	fr_edge_t *edges = malloc(sizeof(fr_edge_t) * (size_t)nt * 3);
	for (i32 t = 0; t < nt; t++) {
		for (i32 k = 0; k < 3; k++) {
			i32 r0                = vrep[ii[t * 3 + k]];
			i32 r1                = vrep[ii[t * 3 + (k + 1) % 3]];
			u64 lo                = (u64)(r0 < r1 ? r0 : r1);
			u64 hi                = (u64)(r0 < r1 ? r1 : r0);
			edges[t * 3 + k].key  = (lo << 32) | hi;
			edges[t * 3 + k].tri  = t;
			edges[t * 3 + k].edge = (u8)k;
		}
	}
	free(vrep);
	qsort(edges, (size_t)nt * 3, sizeof(fr_edge_t), fr_edge_cmp);
	u8 *orig_bnd = calloc((size_t)nt, sizeof(u8));
	for (i32 i = 0; i < nt * 3;) {
		i32 j = i + 1;
		while (j < nt * 3 && edges[j].key == edges[i].key) {
			j++;
		}
		if (j - i == 1) {
			orig_bnd[edges[i].tri] |= (u8)(1u << edges[i].edge);
		}
		i = j;
	}
	free(edges);

	// 2. Area-weighted blue-noise (Mitchell's best-candidate) Voronoi seed placement on surface
	f32 *ta   = malloc(sizeof(f32) * (size_t)nt);
	f32 *ca   = malloc(sizeof(f32) * (size_t)nt);
	f32  area = 0.0f;
	for (i32 t = 0; t < nt; t++) {
		f32 *a     = ip + ii[t * 3] * 3;
		f32 *b     = ip + ii[t * 3 + 1] * 3;
		f32 *c     = ip + ii[t * 3 + 2] * 3;
		f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
		f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
		f32  cx    = e1[1] * e2[2] - e1[2] * e2[1];
		f32  cy    = e1[2] * e2[0] - e1[0] * e2[2];
		f32  cz    = e1[0] * e2[1] - e1[1] * e2[0];
		ta[t]      = sqrtf(cx * cx + cy * cy + cz * cz) * 0.5f;
		area += ta[t];
		ca[t] = area;
	}
	if (area < 1e-9f) {
		free(enor);
		free(wth);
		free(orig_bnd);
		free(ta);
		free(ca);
		return NULL;
	}

	i32  nseeds = np_req;
	f32 *sd_w   = malloc(sizeof(f32) * (size_t)nseeds * 3);
	i32  ncand  = nseeds <= 500 ? 8 : 4;
	for (i32 p = 0; p < nseeds; p++) {
		i32 tries      = p == 0 ? 1 : ncand;
		f32 best_d2    = -1.0f;
		f32 best_pt[3] = {0.0f, 0.0f, 0.0f};
		for (i32 ci = 0; ci < tries; ci++) {
			f32 key = (f32)(p * 13 + ci);
			f32 r   = fracture_rnd(fr, key * 3.17f + 1.0f) * area;
			i32 lo = 0, hi = nt - 1;
			while (lo < hi) {
				i32 mid = (lo + hi) / 2;
				if (ca[mid] < r) {
					lo = mid + 1;
				}
				else {
					hi = mid;
				}
			}
			f32 u = fracture_rnd(fr, key * 5.53f + 11.0f);
			f32 w = fracture_rnd(fr, key * 2.47f + 12.0f);
			if (u + w > 1.0f) {
				u = 1.0f - u;
				w = 1.0f - w;
			}
			f32 *a = ip + ii[lo * 3] * 3;
			f32 *b = ip + ii[lo * 3 + 1] * 3;
			f32 *c = ip + ii[lo * 3 + 2] * 3;
			f32  pt[3];
			for (i32 k = 0; k < 3; k++) {
				pt[k] = a[k] + (b[k] - a[k]) * u + (c[k] - a[k]) * w;
			}
			f32 md2 = 1e30f;
			for (i32 q = 0; q < p; q++) {
				f32 dx = pt[0] - sd_w[q * 3];
				f32 dy = pt[1] - sd_w[q * 3 + 1];
				f32 dz = pt[2] - sd_w[q * 3 + 2];
				f32 d2 = dx * dx + dy * dy + dz * dz;
				if (d2 < md2) {
					md2 = d2;
				}
			}
			if (md2 > best_d2) {
				best_d2    = md2;
				best_pt[0] = pt[0];
				best_pt[1] = pt[1];
				best_pt[2] = pt[2];
			}
		}
		memcpy(sd_w + p * 3, best_pt, sizeof(f32) * 3);
	}
	free(ta);
	free(ca);

	// 3. Invertible 3-octave 3D fracture warp (same crack quality as Solid mode)
	f32             avg_cell = sqrtf(fmaxf(area, 1e-6f) / fmaxf((f32)nseeds, 1.0f));
	fracture_warp_t warp;
	warp.seed   = (i32)(fr->seed * 131.0f) + 7;
	warp.active = fr->roughness > 0.005f;
	f32 rgh     = fminf(fmaxf(fr->roughness, 0.0f), 1.0f);
	warp.freq1  = 2.2f / fmaxf(avg_cell, 0.02f);
	warp.amp1   = rgh * 0.135f * avg_cell;
	warp.freq2  = 5.4f / fmaxf(avg_cell, 0.02f);
	warp.amp2   = rgh * 0.042f * avg_cell;
	warp.freq3  = 11.5f / fmaxf(avg_cell, 0.02f);
	warp.amp3   = rgh * 0.014f * avg_cell;
	f32 lip     = warp.freq1 * warp.amp1 + warp.freq2 * warp.amp2 + warp.freq3 * warp.amp3;
	if (lip > 0.45f) {
		f32 s = 0.45f / lip;
		warp.amp1 *= s;
		warp.amp2 *= s;
		warp.amp3 *= s;
	}

	f32 *sd_q = malloc(sizeof(f32) * (size_t)nseeds * 3);
	for (i32 p = 0; p < nseeds; p++) {
		fracture_warp_fwd(&warp, sd_w + p * 3, sd_q + p * 3);
	}

	// Build base shell triangle mesh, subdivide long edges when rough warp is active, and warp to q-space
	fr_mesh_t base_mesh = {0};
	base_mesh.cap       = nt;
	base_mesh.data      = malloc(sizeof(fr_tri_t) * (size_t)nt);
	for (i32 t = 0; t < nt; t++) {
		fr_tri_t tr = {0};
		tr.bnd_mask = orig_bnd[t];
		for (i32 k = 0; k < 3; k++) {
			i32 v = (i32)ii[t * 3 + k];
			memcpy(tr.v[k].pos, ip + v * 3, sizeof(f32) * 3);
			memcpy(tr.v[k].nor, inn + v * 3, sizeof(f32) * 3);
			memcpy(tr.v[k].enor, enor + v * 3, sizeof(f32) * 3);
			memcpy(tr.v[k].tex, it + v * 2, sizeof(f32) * 2);
			tr.v[k].thick = wth[v];
		}
		fr_mesh_push(&base_mesh, &tr);
	}
	free(enor);
	free(wth);
	free(orig_bnd);

	if (warp.active) {
		f32 max_edge = fmaxf(avg_cell * 0.35f, 1e-4f);
		i32 max_tris = math_max(nt * 4, 24000);
		fracture_subdivide_long(&base_mesh, max_edge, max_tris);
	}

	i32  bnt    = base_mesh.count;
	f32 *btc    = malloc(sizeof(f32) * (size_t)bnt * 3);
	f32 *btr    = malloc(sizeof(f32) * (size_t)bnt);
	f32 *bd_min = malloc(sizeof(f32) * (size_t)bnt);
	for (i32 t = 0; t < bnt; t++) {
		fr_tri_t *tr = &base_mesh.data[t];
		for (i32 k = 0; k < 3; k++) {
			f32 q[3];
			fracture_warp_fwd(&warp, tr->v[k].pos, q);
			memcpy(tr->v[k].pos, q, sizeof(f32) * 3);
		}
		f32 cx         = (tr->v[0].pos[0] + tr->v[1].pos[0] + tr->v[2].pos[0]) / 3.0f;
		f32 cy         = (tr->v[0].pos[1] + tr->v[1].pos[1] + tr->v[2].pos[1]) / 3.0f;
		f32 cz         = (tr->v[0].pos[2] + tr->v[1].pos[2] + tr->v[2].pos[2]) / 3.0f;
		btc[t * 3]     = cx;
		btc[t * 3 + 1] = cy;
		btc[t * 3 + 2] = cz;
		f32 mr2        = 0.0f;
		for (i32 k = 0; k < 3; k++) {
			f32 dx = tr->v[k].pos[0] - cx, dy = tr->v[k].pos[1] - cy, dz = tr->v[k].pos[2] - cz;
			f32 l2 = dx * dx + dy * dy + dz * dz;
			if (l2 > mr2) {
				mr2 = l2;
			}
		}
		btr[t]  = sqrtf(mr2);
		f32 bd2 = 1e30f;
		for (i32 p = 0; p < nseeds; p++) {
			f32 dx = cx - sd_q[p * 3], dy = cy - sd_q[p * 3 + 1], dz = cz - sd_q[p * 3 + 2];
			f32 d2 = dx * dx + dy * dy + dz * dz;
			if (d2 < bd2) {
				bd2 = d2;
			}
		}
		bd_min[t] = sqrtf(bd2);
	}

	// 4. Clip surface triangles cleanly to each Voronoi cell (open shell, no solid interior capping)
	fr_mesh_t *chunks    = calloc((size_t)nseeds, sizeof(fr_mesh_t));
	f32       *chunk_c   = malloc(sizeof(f32) * (size_t)nseeds * 4); // mid-surface centroid xyz, surface area
	f32       *chunk_th  = malloc(sizeof(f32) * (size_t)nseeds);
	i32        chunk_cnt = 0;
	fr_nbr_t  *nbrs      = malloc(sizeof(fr_nbr_t) * (size_t)nseeds);
	fr_mesh_t  work = {0}, scratch = {0};

	for (i32 p = 0; p < nseeds; p++) {
		f32 *sp    = sd_q + p * 3;
		work.count = 0;
		f32 rmax2  = 0.0f;
		for (i32 t = 0; t < bnt; t++) {
			f32 dx = btc[t * 3] - sp[0], dy = btc[t * 3 + 1] - sp[1], dz = btc[t * 3 + 2] - sp[2];
			f32 lim = bd_min[t] + 2.0f * btr[t] + 1e-4f;
			if (dx * dx + dy * dy + dz * dz <= lim * lim) {
				fr_mesh_push(&work, &base_mesh.data[t]);
				for (i32 k = 0; k < 3; k++) {
					f32 *vp = base_mesh.data[t].v[k].pos;
					f32  vx = vp[0] - sp[0], vy = vp[1] - sp[1], vz = vp[2] - sp[2];
					f32  l2 = vx * vx + vy * vy + vz * vz;
					if (l2 > rmax2) {
						rmax2 = l2;
					}
				}
			}
		}
		if (work.count == 0) {
			continue;
		}
		i32 nn = 0;
		for (i32 q = 0; q < nseeds; q++) {
			if (q == p) {
				continue;
			}
			f32 ex = sd_q[q * 3] - sp[0], ey = sd_q[q * 3 + 1] - sp[1], ez = sd_q[q * 3 + 2] - sp[2];
			f32 d2 = ex * ex + ey * ey + ez * ez;
			if (d2 > 1e-10f) {
				nbrs[nn].idx = q;
				nbrs[nn].d2  = d2;
				nn++;
			}
		}
		qsort(nbrs, (size_t)nn, sizeof(fr_nbr_t), fr_nbr_cmp);

		f32 rmax = sqrtf(rmax2);
		for (i32 ni = 0; ni < nn && work.count > 0; ni++) {
			f32 dist = sqrtf(nbrs[ni].d2);
			if (dist > 2.0f * rmax + 1e-4f) {
				break;
			}
			i32  q      = nbrs[ni].idx;
			f32 *sq     = sd_q + q * 3;
			f32  n[3]   = {(sq[0] - sp[0]) / dist, (sq[1] - sp[1]) / dist, (sq[2] - sp[2]) / dist};
			f32  mid[3] = {(sp[0] + sq[0]) * 0.5f, (sp[1] + sq[1]) * 0.5f, (sp[2] + sq[2]) * 0.5f};
			f32  d      = n[0] * mid[0] + n[1] * mid[1] + n[2] * mid[2];
			i32  prev_c = work.count;
			fracture_clip_halfspace_shell(&work, &scratch, n, d);
			if (work.count > 0 && work.count != prev_c) {
				f32 nr2 = 0.0f;
				for (i32 ti = 0; ti < work.count; ti++) {
					for (i32 k = 0; k < 3; k++) {
						f32 *vp = work.data[ti].v[k].pos;
						f32  vx = vp[0] - sp[0], vy = vp[1] - sp[1], vz = vp[2] - sp[2];
						f32  l2 = vx * vx + vy * vy + vz * vz;
						if (l2 > nr2) {
							nr2 = l2;
						}
					}
				}
				rmax = sqrtf(nr2);
			}
		}
		if (work.count == 0) {
			continue;
		}

		// Unwarp vertices back to world space and compute area-weighted mid-surface centroid
		f32 aw     = 0.0f;
		f32 th_sum = 0.0f;
		f32 com[3] = {0.0f, 0.0f, 0.0f};
		for (i32 ti = 0; ti < work.count; ti++) {
			fr_tri_t *tr = &work.data[ti];
			for (i32 k = 0; k < 3; k++) {
				f32 wp[3];
				fracture_warp_inv(&warp, tr->v[k].pos, wp);
				memcpy(tr->v[k].pos, wp, sizeof(f32) * 3);
			}
			f32 *a     = tr->v[0].pos;
			f32 *b     = tr->v[1].pos;
			f32 *c     = tr->v[2].pos;
			f32  e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
			f32  e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
			f32  cx    = e1[1] * e2[2] - e1[2] * e2[1];
			f32  cy    = e1[2] * e2[0] - e1[0] * e2[2];
			f32  cz    = e1[0] * e2[1] - e1[1] * e2[0];
			f32  ar    = 0.5f * sqrtf(cx * cx + cy * cy + cz * cz);
			if (ar < 1e-10f) {
				continue;
			}
			f32 mpos[3] = {0.0f, 0.0f, 0.0f};
			f32 mth     = (tr->v[0].thick + tr->v[1].thick + tr->v[2].thick) / 3.0f;
			for (i32 k = 0; k < 3; k++) {
				f32 ht = tr->v[k].thick * 0.5f;
				mpos[0] += tr->v[k].pos[0] - tr->v[k].enor[0] * ht;
				mpos[1] += tr->v[k].pos[1] - tr->v[k].enor[1] * ht;
				mpos[2] += tr->v[k].pos[2] - tr->v[k].enor[2] * ht;
			}
			aw += ar;
			th_sum += ar * mth;
			com[0] += ar * (mpos[0] / 3.0f);
			com[1] += ar * (mpos[1] / 3.0f);
			com[2] += ar * (mpos[2] / 3.0f);
		}
		if (aw < 1e-8f) {
			continue;
		}
		com[0] /= aw;
		com[1] /= aw;
		com[2] /= aw;

		chunks[chunk_cnt].data  = malloc(sizeof(fr_tri_t) * (size_t)work.count);
		chunks[chunk_cnt].count = work.count;
		chunks[chunk_cnt].cap   = work.count;
		memcpy(chunks[chunk_cnt].data, work.data, sizeof(fr_tri_t) * (size_t)work.count);
		chunk_c[chunk_cnt * 4]     = com[0];
		chunk_c[chunk_cnt * 4 + 1] = com[1];
		chunk_c[chunk_cnt * 4 + 2] = com[2];
		chunk_c[chunk_cnt * 4 + 3] = aw;
		chunk_th[chunk_cnt]        = th_sum / aw;
		chunk_cnt++;
	}

	free(base_mesh.data);
	free(btc);
	free(btr);
	free(bd_min);
	free(sd_w);
	free(sd_q);
	free(nbrs);
	free(work.data);
	free(scratch.data);

	if (chunk_cnt == 0) {
		free(chunks);
		free(chunk_c);
		free(chunk_th);
		return NULL;
	}

	// 5. Extrude each clipped shell chunk into chunk-local geometry (outer + inner + boundary-only rim walls)
	i32 np       = chunk_cnt;
	fr->np_main  = np;
	fr->np       = np;
	fr->cv_start = calloc((size_t)(np + 1), sizeof(i32));
	fr->ci_start = calloc((size_t)(np + 1), sizeof(i32));
	for (i32 p = 0; p < np; p++) {
		i32 ntc  = chunks[p].count;
		i32 nbnd = 0;
		for (i32 ti = 0; ti < ntc; ti++) {
			u8 bm = chunks[p].data[ti].bnd_mask;
			nbnd += ((bm >> 0) & 1u) + ((bm >> 1) & 1u) + ((bm >> 2) & 1u);
		}
		fr->cv_start[p + 1] = fr->cv_start[p] + ntc * 6 + nbnd * 4;
		fr->ci_start[p + 1] = fr->ci_start[p] + ntc * 6 + nbnd * 6;
	}

	i32 tot_v = fr->cv_start[np];
	i32 tot_i = fr->ci_start[np];
	fr->cpos  = malloc(sizeof(f32) * (size_t)tot_v * 3);
	fr->cnor  = malloc(sizeof(f32) * (size_t)tot_v * 3);
	fr->ctex  = malloc(sizeof(f32) * (size_t)tot_v * 2);
	fr->cind  = malloc(sizeof(u32) * (size_t)tot_i);
	fr->pc    = calloc((size_t)np * 4, sizeof(f32));
	fr->lp    = calloc((size_t)np * FRACTURE_K * 3, sizeof(f32));
	fr->sk    = malloc((size_t)np);
	fr->rp    = malloc(sizeof(f32) * (size_t)np);
	fr->rad   = malloc(sizeof(f32) * (size_t)np);
	fr->im    = malloc(sizeof(f32) * (size_t)np);
	fr->ii    = malloc(sizeof(f32) * (size_t)np);
	fr->gs    = calloc((size_t)(np + 1), sizeof(i32));
	fr->lg    = malloc(sizeof(f32) * (size_t)(np * 24 + 1) * 3);

	i32 ng = 0;
	for (i32 p = 0; p < np; p++) {
		f32 com[3] = {chunk_c[p * 4], chunk_c[p * 4 + 1], chunk_c[p * 4 + 2]};
		f32 pa     = fmaxf(chunk_c[p * 4 + 3], 1e-6f);
		f32 avg_th = chunk_th[p];
		memcpy(fr->pc + p * 4, chunk_c + p * 4, sizeof(f32) * 4);

		i32 vb   = fr->cv_start[p];
		i32 ib   = fr->ci_start[p];
		i32 lv   = 0;
		i32 li   = 0;
		i32 ntc  = chunks[p].count;
		f32 rmax = 0.0f;

		for (i32 ti = 0; ti < ntc; ti++) {
			fr_tri_t *tr = &chunks[p].data[ti];
			f32       op_v[3][3], ip_v[3][3];
			for (i32 k = 0; k < 3; k++) {
				const fr_vtx_t *v  = &tr->v[k];
				f32             ox = v->pos[0] - com[0], oy = v->pos[1] - com[1], oz = v->pos[2] - com[2];
				f32             ix = ox - v->enor[0] * v->thick, iy = oy - v->enor[1] * v->thick, iz = oz - v->enor[2] * v->thick;
				op_v[k][0] = ox;
				op_v[k][1] = oy;
				op_v[k][2] = oz;
				ip_v[k][0] = ix;
				ip_v[k][1] = iy;
				ip_v[k][2] = iz;
				f32 d1     = sqrtf(ox * ox + oy * oy + oz * oz);
				f32 d2     = sqrtf(ix * ix + iy * iy + iz * iz);
				if (d1 > rmax) {
					rmax = d1;
				}
				if (d2 > rmax) {
					rmax = d2;
				}
				i32 go               = vb + lv + k;
				i32 gi               = vb + lv + 3 + k;
				fr->cpos[go * 3]     = ox;
				fr->cpos[go * 3 + 1] = oy;
				fr->cpos[go * 3 + 2] = oz;
				fr->cnor[go * 3]     = v->nor[0];
				fr->cnor[go * 3 + 1] = v->nor[1];
				fr->cnor[go * 3 + 2] = v->nor[2];
				fr->ctex[go * 2]     = v->tex[0];
				fr->ctex[go * 2 + 1] = v->tex[1];

				fr->cpos[gi * 3]     = ix;
				fr->cpos[gi * 3 + 1] = iy;
				fr->cpos[gi * 3 + 2] = iz;
				fr->cnor[gi * 3]     = -v->nor[0];
				fr->cnor[gi * 3 + 1] = -v->nor[1];
				fr->cnor[gi * 3 + 2] = -v->nor[2];
				fr->ctex[gi * 2]     = v->tex[0];
				fr->ctex[gi * 2 + 1] = v->tex[1];
			}
			fr->cind[ib + li + 0] = (u32)(lv + 0);
			fr->cind[ib + li + 1] = (u32)(lv + 1);
			fr->cind[ib + li + 2] = (u32)(lv + 2);
			fr->cind[ib + li + 3] = (u32)(lv + 3);
			fr->cind[ib + li + 4] = (u32)(lv + 5);
			fr->cind[ib + li + 5] = (u32)(lv + 4);
			lv += 6;
			li += 6;

			// Emit side-wall quads ONLY along chunk boundary / Voronoi cut edges
			for (i32 k = 0; k < 3; k++) {
				if ((tr->bnd_mask & (1u << k)) == 0) {
					continue;
				}
				i32             kn  = (k + 1) % 3;
				const fr_vtx_t *va  = &tr->v[k];
				const fr_vtx_t *vb2 = &tr->v[kn];
				f32             e1x = ip_v[k][0] - op_v[k][0], e1y = ip_v[k][1] - op_v[k][1], e1z = ip_v[k][2] - op_v[k][2];
				f32             e2x = op_v[kn][0] - op_v[k][0], e2y = op_v[kn][1] - op_v[k][1], e2z = op_v[kn][2] - op_v[k][2];
				f32             nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
				f32             nl = sqrtf(nx * nx + ny * ny + nz * nz);
				if (nl > 1e-9f) {
					nx /= nl;
					ny /= nl;
					nz /= nl;
				}
				else {
					nx = e2y * va->nor[2] - e2z * va->nor[1];
					ny = e2z * va->nor[0] - e2x * va->nor[2];
					nz = e2x * va->nor[1] - e2y * va->nor[0];
					nl = fmaxf(sqrtf(nx * nx + ny * ny + nz * nz), 1e-6f);
					nx /= nl;
					ny /= nl;
					nz /= nl;
				}
				f32 eu = vb2->tex[0] - va->tex[0];
				f32 ev = vb2->tex[1] - va->tex[1];
				i32 gw = vb + lv;
				memcpy(fr->cpos + (gw + 0) * 3, op_v[k], sizeof(f32) * 3);
				memcpy(fr->cpos + (gw + 1) * 3, op_v[kn], sizeof(f32) * 3);
				memcpy(fr->cpos + (gw + 2) * 3, ip_v[k], sizeof(f32) * 3);
				memcpy(fr->cpos + (gw + 3) * 3, ip_v[kn], sizeof(f32) * 3);
				fr->ctex[(gw + 0) * 2]     = va->tex[0];
				fr->ctex[(gw + 0) * 2 + 1] = va->tex[1];
				fr->ctex[(gw + 1) * 2]     = vb2->tex[0];
				fr->ctex[(gw + 1) * 2 + 1] = vb2->tex[1];
				fr->ctex[(gw + 2) * 2]     = va->tex[0] - ev * 0.5f;
				fr->ctex[(gw + 2) * 2 + 1] = va->tex[1] + eu * 0.5f;
				fr->ctex[(gw + 3) * 2]     = vb2->tex[0] - ev * 0.5f;
				fr->ctex[(gw + 3) * 2 + 1] = vb2->tex[1] + eu * 0.5f;
				for (i32 q = 0; q < 4; q++) {
					fr->cnor[(gw + q) * 3]     = nx;
					fr->cnor[(gw + q) * 3 + 1] = ny;
					fr->cnor[(gw + q) * 3 + 2] = nz;
				}
				fr->cind[ib + li + 0] = (u32)(lv + 0);
				fr->cind[ib + li + 1] = (u32)(lv + 2);
				fr->cind[ib + li + 2] = (u32)(lv + 1);
				fr->cind[ib + li + 3] = (u32)(lv + 1);
				fr->cind[ib + li + 4] = (u32)(lv + 2);
				fr->cind[ib + li + 5] = (u32)(lv + 3);
				lv += 4;
				li += 6;
			}
		}

		// Ground points: up to 24 farthest-point-sampled extreme vertices of the chunk
		i32  nvc = fr->cv_start[p + 1] - vb;
		f32 *md  = malloc(sizeof(f32) * (size_t)math_max(nvc, 1));
		for (i32 i = 0; i < nvc; i++) {
			md[i] = 1e9f;
		}
		i32 pick   = 0;
		f32 best_d = -1.0f;
		for (i32 i = 0; i < nvc; i++) {
			f32 *q = fr->cpos + (vb + i) * 3;
			f32  d = q[0] * q[0] + q[1] * q[1] + q[2] * q[2];
			if (d > best_d) {
				best_d = d;
				pick   = i;
			}
		}
		fr->gs[p]  = ng;
		i32 ng_max = nvc < 24 ? nvc : 24;
		for (i32 s = 0; s < ng_max; s++) {
			f32 *q             = fr->cpos + (vb + pick) * 3;
			fr->lg[ng * 3]     = q[0] * fr->shrink;
			fr->lg[ng * 3 + 1] = q[1] * fr->shrink;
			fr->lg[ng * 3 + 2] = q[2] * fr->shrink;
			ng++;
			f32 farthest = -1.0f;
			i32 npick    = pick;
			for (i32 i = 0; i < nvc; i++) {
				f32 *v2 = fr->cpos + (vb + i) * 3;
				f32  dx = v2[0] - q[0], dy = v2[1] - q[1], dz = v2[2] - q[2];
				f32  d2 = dx * dx + dy * dy + dz * dz;
				if (d2 < md[i]) {
					md[i] = d2;
				}
				if (md[i] > farthest) {
					farthest = md[i];
					npick    = i;
				}
			}
			pick = npick;
		}
		free(md);

		// Collision spheres: prefer interior (non-boundary) mid-surface centroids to stay away from seams
		f32 sr    = fmaxf(fminf(0.22f * sqrtf(pa / FRACTURE_K), avg_cell * 0.12f), fmaxf(avg_th * 0.5f, 0.005f));
		f32 mass  = fmaxf(pa * fmaxf(avg_th, 0.005f) * 500.0f, 0.05f);
		fr->rp[p] = sr;
		fr->im[p] = 1.0f / mass;

		f32 *pool     = malloc(sizeof(f32) * (size_t)ntc * 3);
		i32  pool_cnt = 0;
		for (i32 pass = 0; pass < 2 && pool_cnt == 0; pass++) {
			for (i32 ti = 0; ti < ntc; ti++) {
				fr_tri_t *tr = &chunks[p].data[ti];
				if (pass == 0 && tr->bnd_mask != 0) {
					continue;
				}
				f32 mx = 0.0f, my = 0.0f, mz = 0.0f;
				for (i32 k = 0; k < 3; k++) {
					f32 ht = tr->v[k].thick * 0.5f;
					mx += tr->v[k].pos[0] - tr->v[k].enor[0] * ht;
					my += tr->v[k].pos[1] - tr->v[k].enor[1] * ht;
					mz += tr->v[k].pos[2] - tr->v[k].enor[2] * ht;
				}
				pool[pool_cnt * 3]     = mx / 3.0f - com[0];
				pool[pool_cnt * 3 + 1] = my / 3.0f - com[1];
				pool[pool_cnt * 3 + 2] = mz / 3.0f - com[2];
				pool_cnt++;
			}
			if (pass == 0 && pool_cnt < FRACTURE_K && ntc > pool_cnt) {
				pool_cnt = 0; // Fall back to all triangles if too few strictly-interior triangles exist
			}
		}

		i32 skp    = pool_cnt < FRACTURE_K ? pool_cnt : FRACTURE_K;
		fr->sk[p]  = (u8)math_max(skp, 1);
		f32 *pmd   = malloc(sizeof(f32) * (size_t)math_max(pool_cnt, 1));
		i32  spik  = 0;
		f32  bdist = 1e30f;
		for (i32 i = 0; i < pool_cnt; i++) {
			pmd[i] = 1e9f;
			f32 *q = pool + i * 3;
			f32  d = q[0] * q[0] + q[1] * q[1] + q[2] * q[2];
			if (d < bdist) {
				bdist = d;
				spik  = i;
			}
		}
		f32 r2sum = 0.0f;
		for (i32 s = 0; s < skp; s++) {
			f32 *q = pool + spik * 3;
			f32 *l = fr->lp + (p * FRACTURE_K + s) * 3;
			l[0]   = q[0];
			l[1]   = q[1];
			l[2]   = q[2];
			f32 l2 = l[0] * l[0] + l[1] * l[1] + l[2] * l[2];
			r2sum += l2;
			rmax         = fmaxf(rmax, sqrtf(l2) + sr);
			f32 farthest = -1.0f;
			i32 npick    = spik;
			for (i32 i = 0; i < pool_cnt; i++) {
				f32 *v2 = pool + i * 3;
				f32  dx = v2[0] - q[0], dy = v2[1] - q[1], dz = v2[2] - q[2];
				f32  d2 = dx * dx + dy * dy + dz * dz;
				if (d2 < pmd[i]) {
					pmd[i] = d2;
				}
				if (pmd[i] > farthest) {
					farthest = pmd[i];
					npick    = i;
				}
			}
			spik = npick;
		}
		free(pool);
		free(pmd);
		fr->rad[p] = fmaxf(rmax, sr);
		fr->ii[p]  = 1.0f / fmaxf(mass * (r2sum / fmaxf((f32)fr->sk[p], 1.0f) + 0.4f * sr * sr + 0.05f * rmax * rmax), 1e-6f);
	}
	fr->gs[np] = ng;
	fracture_resolve_rest_overlaps(fr);

	for (i32 p = 0; p < np; p++) {
		free(chunks[p].data);
	}
	free(chunks);
	free(chunk_c);
	free(chunk_th);

	// 6. Initialize state and release schedule (supporting Bottom Up, Top Down, Radial + Shift/Direction)
	fr->st  = calloc((size_t)np * FRACTURE_BS, sizeof(f32));
	fr->t0  = malloc(sizeof(f32) * (size_t)np);
	f32 sh  = fmaxf(fr->shift, 0.0f);
	f32 s01 = fminf(sh, 1.0f);
	if (sh > 0.0f) {
		f32 rad        = fr->dir * (3.14159265f / 180.0f);
		fr->lean_ax[0] = -sinf(rad);
		fr->lean_ax[1] = cosf(rad);
	}
	f32 asym_x = -fr->lean_ax[1];
	f32 asym_y = fr->lean_ax[0];
	f32 max_r  = fmaxf(sqrtf(hx * hx + hy * hy) * 0.5f, 0.01f);
	for (i32 p = 0; p < np; p++) {
		f32 *s = fr->st + p * FRACTURE_BS;
		s[0]   = fr->pc[p * 4];
		s[1]   = fr->pc[p * 4 + 1];
		s[2]   = fr->pc[p * 4 + 2];
		s[6]   = 1.0f;
		f32 zn = fminf(fmaxf((fr->pc[p * 4 + 2] - fr->bmin[2]) / hz, 0.0f), 1.0f);
		f32 ox = fr->pc[p * 4] - fr->mcx, oy = fr->pc[p * 4 + 1] - fr->mcy;
		f32 ol  = fmaxf(sqrtf(ox * ox + oy * oy), 0.0001f);
		f32 lat = fminf(fmaxf(0.5f + 0.5f * ((ox * asym_x + oy * asym_y) / max_r), 0.0f), 1.0f);
		if (fr->collapse == FRACTURE_COLLAPSE_IMPACT) {
			fr->t0[p] = 1e9f;
		}
		else if (fr->collapse == FRACTURE_COLLAPSE_RADIAL) {
			f32 rn    = fminf(ol / max_r, 1.0f);
			f32 wr    = 0.75f - 0.30f * s01;
			f32 wlat  = 0.35f * s01;
			f32 wrnd  = 0.25f - 0.05f * s01;
			fr->t0[p] = fr->start + fr->spread * (wr * rn + wlat * lat + wrnd * fracture_rnd(fr, p * 5.31f + 2.0f));
		}
		else {
			f32 wz    = 0.65f - 0.25f * s01;
			f32 wlat  = 0.35f * s01;
			f32 wrnd  = 0.35f - 0.10f * s01;
			fr->t0[p] = fr->start + fr->spread * (wrnd * fracture_rnd(fr, p * 5.31f + 2.0f) +
			                                      wz * (fr->collapse == FRACTURE_COLLAPSE_BOTTOM ? zn : (1.0f - zn)) + wlat * lat);
		}
	}
	return fr;
}

static void fracture_gpu_init(mesh_fracture_t *fr);

// NULL when there are no chunks
mesh_fracture_t *mesh_fracture_create(mesh_geo_t *in, ui_node_t *node) {
	i32 np        = (i32)floorf(fracture_input(node, 1, 100.0f) + 0.5f);
	f32 start     = fracture_input(node, 2, 20.0f);
	f32 spread    = fracture_input(node, 3, 90.0f);
	f32 blast     = fracture_input(node, 4, 0.6f);
	f32 spin      = fracture_input(node, 5, 2.0f);
	f32 thick     = fmaxf(fracture_input(node, 6, 0.1f), 0.001f);
	f32 gap       = fracture_input(node, 7, 0.02f);
	f32 seed      = fracture_input(node, 8, 1.0f);
	f32 roughness = fracture_input(node, 9, 0.35f);
	f32 debris    = fracture_input(node, 10, 0.5f);
	f32 shift     = fmaxf(fracture_input(node, 11, 0.0f), 0.0f);
	f32 dir       = fracture_input(node, 12, 0.0f);
	// Backward compatibility: older .arm nodes without Mode/Collapse buttons default to Shell + Top Down
	i32 mode     = fracture_button(node, 0, FRACTURE_MODE_SHELL);
	i32 collapse = fracture_button(node, 1, FRACTURE_COLLAPSE_TOP);

	i32 nv = in->vertex_count;
	i32 nt = in->index_count / 3;
	if (np < 1 || nt == 0) {
		return NULL;
	}
	mesh_fracture_t *fr = calloc(1, sizeof(mesh_fracture_t));
	fr->nt              = nt;
	fr->nv              = nv;
	fr->mode            = mode;
	fr->collapse        = collapse;
	fr->start           = collapse == FRACTURE_COLLAPSE_IMPACT ? 1e9f : start;
	fr->spread          = spread;
	fr->blast           = blast;
	fr->spin            = spin;
	fr->shrink          = 1.0f - gap;
	fr->seed            = seed;
	fr->roughness       = roughness;
	fr->debris          = debris;
	fr->shift           = shift;
	fr->dir             = dir;

	f32 *ip      = in->pos;
	f32  bmin[3] = {1e9f, 1e9f, 1e9f};
	f32  bmax[3] = {-1e9f, -1e9f, -1e9f};
	for (i32 i = 0; i < nv; i++) {
		for (i32 k = 0; k < 3; k++) {
			bmin[k] = fminf(bmin[k], ip[i * 3 + k]);
			bmax[k] = fmaxf(bmax[k], ip[i * 3 + k]);
		}
	}
	memcpy(fr->bmin, bmin, sizeof(f32) * 3);
	memcpy(fr->bmax, bmax, sizeof(f32) * 3);
	fr->mcx = (bmin[0] + bmax[0]) * 0.5f;
	fr->mcy = (bmin[1] + bmax[1]) * 0.5f;

	if (mode == FRACTURE_MODE_SOLID) {
		if (mesh_fracture_create_solid(in, fr, np) == NULL) {
			free(fr);
			return NULL;
		}
	}
	else {
		if (mesh_fracture_create_shell(in, fr, np, thick) == NULL) {
			free(fr);
			return NULL;
		}
	}

	fracture_gpu_init(fr);
	return fr;
}

// Minimal GPU compute fracture physics (matches base/shaders/compute/gpu_fracture.shader)
#define FRACTURE_GPU_MAXC  65536
#define FRACTURE_GPU_MAXB  64
#define FRACTURE_GPU_ITER  10
#define FRACTURE_GPU_SLOTS 16

enum {
	FR_S_ST   = 0,
	FR_S_PROP = 1,
	FR_S_META = 2,
	FR_S_LP   = 3,
	FR_S_LG   = 4,
	FR_S_HCNT = 5,
	FR_S_HBKT = 6,
	FR_S_NC   = 7,
	FR_S_CT   = 8,
	FR_S_ACC  = 9,
	FR_S_RB   = 10,
};
enum {
	FR_K_FORCES    = 0,
	FR_K_CLEAR     = 1,
	FR_K_HASH      = 2,
	FR_K_DETECT    = 3,
	FR_K_SOLVE     = 4,
	FR_K_APPLY     = 5,
	FR_K_INTEGRATE = 6,
};

typedef struct {
	u32 op[4];
	u32 counts[4];
	f32 grav[4];
	f32 params[4];
	f32 ground[4];
} fracture_gpu_const_t;

static void *fracture_gpu_kernel = NULL;
static i32   fracture_gpu_state  = 0; // 0 untried, 1 ready, 2 unavailable

static void fracture_gpu_run(mesh_fracture_t *fr, fracture_gpu_const_t *k, i32 kernel, i32 items) {
	if (items <= 0) {
		return;
	}
	u32 groups = (u32)(items + 63) / 64;
	u32 gx     = groups < 32768 ? groups : 32768;
	k->op[0]   = (u32)kernel;
	k->op[1]   = (u32)items;
	k->op[2]   = gx * 64;
	k->op[3]   = (u32)fr->np_main;
	gpu_kernel_dispatch(fracture_gpu_kernel, fr->gpu_buf, k, sizeof(*k), gx, (groups + gx - 1) / gx);
}

static void fracture_gpu_init(mesh_fracture_t *fr) {
	if (fracture_gpu_state == 0) {
		fracture_gpu_state = 2;
		char path[512];
		snprintf(path, sizeof(path), "%sgpu_fracture%s", data_path(), sys_shader_ext());
		buffer_t *shader = iron_load_blob(path);
		if (shader != NULL) {
			fracture_gpu_kernel = gpu_kernel_create(shader->buffer, (i32)shader->length);
			fracture_gpu_state  = fracture_gpu_kernel != NULL ? 1 : 2;
			iron_delete_blob(shader);
		}
	}
	if (fracture_gpu_state != 1 || fr->np <= 0) {
		return;
	}

	// Probe static ground plane height once using physics_collide_point
	fr->gpu_has_ground  = false;
	fr->gpu_ground_z    = fr->bmin[2];
	fr->gpu_ground_n[0] = 0.0f;
	fr->gpu_ground_n[1] = 0.0f;
	fr->gpu_ground_n[2] = 1.0f;
	for (f32 probe_z = fr->bmin[2] + 0.05f; probe_z >= fr->bmin[2] - 2.0f; probe_z -= 0.05f) {
		vec4_t        p = {fr->mcx, fr->mcy, probe_z, 1.0f};
		physics_hit_t hit;
		if (physics_collide_point(&p, 0.06f, &hit) && hit.body == NULL) {
			fr->gpu_has_ground = true;
			fr->gpu_ground_z   = p.z - 0.06f;
			break;
		}
	}

	i32 np      = fr->np;
	i32 ng      = fr->gs[np];
	f32 max_rad = 0.05f;
	for (i32 b = 0; b < np; b++) {
		if (fr->rad[b] > max_rad) {
			max_rad = fr->rad[b];
		}
	}
	fr->gpu_inv_cell = 1.0f / fmaxf(max_rad * 2.0f, 0.05f);

	u64 sizes[11] = {
	    (u64)np * FRACTURE_BS,
	    (u64)np * 4,
	    (u64)np * 4,
	    (u64)np * FRACTURE_K * 3,
	    (u64)math_max(ng, 1) * 3,
	    2048,
	    2048 * 32,
	    1,
	    (u64)FRACTURE_GPU_MAXC * 16,
	    (u64)np * 8,
	    (u64)FRACTURE_GPU_MAXB * 20,
	};
	u64 at = FRACTURE_GPU_SLOTS;
	memset(fr->gpu_slots, 0, sizeof(fr->gpu_slots));
	for (i32 i = 0; i < 11; i++) {
		fr->gpu_slots[i] = (u32)at;
		at += sizes[i];
	}
	fr->gpu_buf = gpu_storage_create(at * 4);
	if (fr->gpu_buf == NULL) {
		return;
	}

	// Upload header and static chunk geometry/properties once
	gpu_storage_write(fr->gpu_buf, 0, fr->gpu_slots, sizeof(fr->gpu_slots));
	f32 *prop = malloc(sizeof(f32) * np * 4);
	u32 *meta = malloc(sizeof(u32) * np * 4);
	for (i32 b = 0; b < np; b++) {
		prop[b * 4 + 0] = fr->im[b];
		prop[b * 4 + 1] = fr->ii[b];
		prop[b * 4 + 2] = fr->rp[b];
		prop[b * 4 + 3] = fr->rad[b];
		meta[b * 4 + 0] = (u32)fr->sk[b];
		meta[b * 4 + 1] = (u32)fr->gs[b];
		meta[b * 4 + 2] = (u32)fr->gs[b + 1];
		meta[b * 4 + 3] = (b >= fr->np_main && fr->dparent != NULL) ? (u32)fr->dparent[b - fr->np_main] : 0xffffffffu;
	}
	gpu_storage_write(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_PROP] * 4, prop, (u64)np * 4 * sizeof(f32));
	gpu_storage_write(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_META] * 4, meta, (u64)np * 4 * sizeof(u32));
	gpu_storage_write(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_LP] * 4, fr->lp, (u64)np * FRACTURE_K * 3 * sizeof(f32));
	if (ng > 0) {
		gpu_storage_write(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_LG] * 4, fr->lg, (u64)ng * 3 * sizeof(f32));
	}
	free(prop);
	free(meta);
}

static void fracture_gpu_frame(mesh_fracture_t *fr, f32 dt, const f32 *body_rows, i32 body_count) {
	i32                  np  = fr->np;
	vec4_t               g   = physics_get_gravity();
	f32                  sdt = dt / FRACTURE_SUB;
	fracture_gpu_const_t k   = {
	    .counts = {(u32)np, FRACTURE_GPU_MAXC, fr->gpu_has_ground ? 1u : 0u, (u32)body_count},
	    .grav   = {g.x, g.y, g.z, sdt},
	    .params = {fr->gpu_inv_cell, fr->mode == FRACTURE_MODE_SOLID ? 0.78f : 0.6f, fr->mode == FRACTURE_MODE_SOLID ? 0.12f : 0.25f, fr->gpu_ground_z},
	    .ground = {fr->gpu_ground_n[0], fr->gpu_ground_n[1], fr->gpu_ground_n[2], fr->shrink},
	};
	f32 sub_rows[FRACTURE_GPU_MAXB * 20];
	gpu_storage_write(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_ST] * 4, fr->st, (u64)np * FRACTURE_BS * sizeof(f32));
	for (i32 s = 0; s < FRACTURE_SUB; s++) {
		if (body_count > 0) {
			f32 back = (f32)(FRACTURE_SUB - 1 - s) * sdt;
			memcpy(sub_rows, body_rows, (size_t)body_count * 20 * sizeof(f32));
			for (i32 bi = 0; bi < body_count; bi++) {
				f32 *r = sub_rows + bi * 20;
				r[0] -= r[12] * back;
				r[1] -= r[13] * back;
				r[2] -= r[14] * back;
			}
			gpu_storage_write(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_RB] * 4, sub_rows, (u64)body_count * 20 * sizeof(f32));
		}
		fracture_gpu_run(fr, &k, FR_K_FORCES, np);
		fracture_gpu_run(fr, &k, FR_K_CLEAR, 2048);
		fracture_gpu_run(fr, &k, FR_K_HASH, fr->np_main);
		fracture_gpu_run(fr, &k, FR_K_DETECT, np);
		for (i32 it = 0; it < FRACTURE_GPU_ITER; it++) {
			fracture_gpu_run(fr, &k, FR_K_SOLVE, FRACTURE_GPU_MAXC);
			fracture_gpu_run(fr, &k, FR_K_APPLY, np);
		}
		fracture_gpu_run(fr, &k, FR_K_INTEGRATE, np);
	}
	gpu_storage_read(fr->gpu_buf, (u64)fr->gpu_slots[FR_S_ST] * 4, fr->st, (u64)np * FRACTURE_BS * sizeof(f32));
}

void mesh_fracture_destroy(mesh_fracture_t *fr) {
	if (fr == NULL) {
		return;
	}
	if (fr->gpu_buf != NULL) {
		gpu_storage_destroy(fr->gpu_buf);
	}
	free(fr->st);
	free(fr->pid);
	free(fr->t0);
	free(fr->pc);
	free(fr->lp);
	free(fr->sk);
	free(fr->lg);
	free(fr->gs);
	free(fr->rp);
	free(fr->rad);
	free(fr->im);
	free(fr->ii);
	free(fr->th);
	free(fr->cv_start);
	free(fr->ci_start);
	free(fr->cpos);
	free(fr->cnor);
	free(fr->ctex);
	free(fr->cind);
	free(fr->dparent);
	free(fr->doff);
	free(fr->crack_dir);
	free(fr);
}

// Called once per frame after the rigid bodies (runs GPU fracture sequentially alongside GPU ocean/fluid)
void mesh_fracture_frame(mesh_fracture_t *fr, i32 frame, f32 dt, physics_sim_t *grid) {
	f32   body_rows[FRACTURE_GPU_MAXB * 20];
	void *body_ptrs[FRACTURE_GPU_MAXB];
	i32   body_count = physics_collect_rigid_bodies(body_rows, body_ptrs, FRACTURE_GPU_MAXB);

	fracture_update_kinematic_upper(fr, frame, dt);
	fracture_apply_impacts(fr, frame, dt, body_rows, body_ptrs, body_count);
	for (i32 p = 0; p < fr->np; p++) {
		if (fr->st[p * FRACTURE_BS + 13] < 0.5f && fr->t0[p] <= frame) {
			fracture_release(fr, p);
		}
	}
	fracture_apply_external(fr, dt, grid);
	if (fr->gpu_buf != NULL) {
		fracture_gpu_frame(fr, dt, body_rows, body_count);
	}
}

// FRACTURE_PS floats per chunk
void mesh_fracture_poses(mesh_fracture_t *fr, f32 *out) {
	for (i32 p = 0; p < fr->np; p++) {
		memcpy(out + p * FRACTURE_PS, fr->st + p * FRACTURE_BS, sizeof(f32) * 7);
		out[p * FRACTURE_PS + 7] = fr->st[p * FRACTURE_BS + 13];
	}
}

// Position and velocity per ground point
i32 mesh_fracture_obstacles(mesh_fracture_t *fr, f32 *out) {
	f32 a[3];
	for (i32 b = 0; b < fr->np; b++) {
		f32 *s = fr->st + b * FRACTURE_BS;
		for (i32 i = fr->gs[b]; i < fr->gs[b + 1]; i++) {
			fracture_qrot(s + 3, fr->lg[i * 3], fr->lg[i * 3 + 1], fr->lg[i * 3 + 2], a);
			f32 *o = out + i * 6;
			o[0]   = s[0] + a[0];
			o[1]   = s[1] + a[1];
			o[2]   = s[2] + a[2];
			o[3]   = s[7] + s[11] * a[2] - s[12] * a[1];
			o[4]   = s[8] + s[12] * a[0] - s[10] * a[2];
			o[5]   = s[9] + s[10] * a[1] - s[11] * a[0];
		}
	}
	return fr->gs[fr->np];
}

void mesh_fracture_ocean_bodies(mesh_fracture_t *fr, physics_ocean_t *ocean) {
	if (fr == NULL || ocean == NULL) {
		return;
	}
	for (i32 b = 0; b < fr->np; b++) {
		if (!fracture_dynamic(fr, b)) {
			continue;
		}
		f32   *s   = fr->st + b * FRACTURE_BS;
		f32    rad = fmaxf(fr->rad[b] * 0.7f, 0.03f);
		vec4_t pos = {s[0], s[1], s[2], 1.0f};
		vec4_t hlf = {rad, rad, rad, 0.0f};
		quat_t rot = {s[3], s[4], s[5], s[6]};
		vec4_t vel = {s[7], s[8], s[9], 0.0f};
		physics_ocean_add_body(ocean, pos, hlf, rot, vel, 0);
	}
}

void mesh_fracture_hair_spheres(mesh_fracture_t *fr, physics_hair_t *hair) {
	if (fr == NULL || hair == NULL) {
		return;
	}
	for (i32 b = 0; b < fr->np; b++) {
		if (b >= fr->np_main && fr->st[b * FRACTURE_BS + 13] < 0.5f) {
			continue;
		}
		f32   *s   = fr->st + b * FRACTURE_BS;
		f32    rad = fmaxf(fr->rad[b] * 0.75f, 0.02f);
		vec4_t pos = {s[0], s[1], s[2], 1.0f};
		vec4_t vel = {s[7], s[8], s[9], 0.0f};
		physics_hair_add_extra_sphere(hair, pos, rad, vel);
	}
}

// Pushes a small sphere out of the chunks, no push back
i32 mesh_fracture_collide(mesh_fracture_t *fr, vec4_t *pos, f32 radius, physics_hit_t *hit) {
	i32 any = 0;
	f32 pa[3];
	for (i32 b = 0; b < fr->np; b++) {
		if (b >= fr->np_main && fr->st[b * FRACTURE_BS + 13] < 0.5f) {
			continue;
		}
		f32 *s  = fr->st + b * FRACTURE_BS;
		f32  dx = pos->x - s[0], dy = pos->y - s[1], dz = pos->z - s[2];
		f32  rr = fr->rad[b] + radius;
		if (dx * dx + dy * dy + dz * dz > rr * rr) {
			continue;
		}
		bool touch = false;
		f32  r     = fr->rp[b] + radius;
		i32  kb    = fr->sk[b];
		for (i32 i = 0; i < kb; i++) {
			fracture_sphere_world(fr, b, i, pa);
			f32 ex = pos->x - pa[0], ey = pos->y - pa[1], ez = pos->z - pa[2];
			f32 e2 = ex * ex + ey * ey + ez * ez;
			if (e2 >= r * r || e2 < 1e-12f) {
				continue;
			}
			f32 e  = sqrtf(e2);
			pos->x = pa[0] + ex / e * r;
			pos->y = pa[1] + ey / e * r;
			pos->z = pa[2] + ez / e * r;
			touch  = true;
		}
		if (touch) {
			f32 ax = pos->x - s[0], ay = pos->y - s[1], az = pos->z - s[2];
			*hit = (physics_hit_t){{s[7] + s[11] * az - s[12] * ay, s[8] + s[12] * ax - s[10] * az, s[9] + s[10] * ay - s[11] * ax, 0.0f}, NULL};
			any  = 1;
		}
	}
	return any;
}

#define FRACTURE_ASM_MAX_THREADS 16

typedef struct {
	mesh_fracture_t *fr;
	f32             *frm;
	i32             *v_off;
	i32             *i_off;
	f32             *op;
	f32             *on;
	f32             *ot;
	u32             *oi;
	mat4_t           inv_m;
	mat4_t           nm;
	i32              frame;
	i32              p_begin;
	i32              p_end;
	bool             need_norm;
} fracture_asm_job_t;

static void fracture_asm_worker(void *arg) {
	fracture_asm_job_t *job    = (fracture_asm_job_t *)arg;
	mesh_fracture_t    *fr     = job->fr;
	f32                *frm    = job->frm;
	f32                 shrink = fr->shrink;
	const f32          *im     = job->inv_m.m;
	const f32          *nm     = job->nm.m;
	bool                nn     = job->need_norm;
	for (i32 p = job->p_begin; p < job->p_end; p++) {
		i32 vo = job->v_off[p];
		if (vo < 0) {
			continue;
		}
		f32 *r  = frm + p * FRACTURE_PS;
		i32  vs = fr->cv_start[p], ve = fr->cv_start[p + 1];
		i32  is = fr->ci_start[p], ie = fr->ci_start[p + 1];
		f32  sh = p < fr->np_main ? shrink : 1.0f;
		f32  jx = 0.0f, jy = 0.0f, jz = 0.0f;
		if (p < fr->np_main && r[7] < 0.5f) {
			f32 pre = fr->t0[p] - job->frame;
			if (pre > 0.0f && pre < 10.0f) {
				f32 amp = 0.004f * (1.0f - pre / 10.0f);
				jx      = (fracture_rnd(fr, p * 1.3f + job->frame * 0.71f) - 0.5f) * amp;
				jy      = (fracture_rnd(fr, p * 2.9f + job->frame * 0.37f) - 0.5f) * amp;
				jz      = (fracture_rnd(fr, p * 3.7f + job->frame * 0.53f) - 0.5f) * amp;
			}
		}
		f32 qx = r[3], qy = r[4], qz = r[5], qw = r[6];
		f32 r00 = 1.0f - 2.0f * (qy * qy + qz * qz), r01 = 2.0f * (qx * qy - qw * qz), r02 = 2.0f * (qx * qz + qw * qy);
		f32 r10 = 2.0f * (qx * qy + qw * qz), r11 = 1.0f - 2.0f * (qx * qx + qz * qz), r12 = 2.0f * (qy * qz - qw * qx);
		f32 r20 = 2.0f * (qx * qz - qw * qy), r21 = 2.0f * (qy * qz + qw * qx), r22 = 1.0f - 2.0f * (qx * qx + qy * qy);

		// Combined position transform: inv_m * (R * (sh * v) + pos + jitter)
		f32 m00 = (im[0] * r00 + im[4] * r10 + im[8] * r20) * sh;
		f32 m01 = (im[0] * r01 + im[4] * r11 + im[8] * r21) * sh;
		f32 m02 = (im[0] * r02 + im[4] * r12 + im[8] * r22) * sh;
		f32 m10 = (im[1] * r00 + im[5] * r10 + im[9] * r20) * sh;
		f32 m11 = (im[1] * r01 + im[5] * r11 + im[9] * r21) * sh;
		f32 m12 = (im[1] * r02 + im[5] * r12 + im[9] * r22) * sh;
		f32 m20 = (im[2] * r00 + im[6] * r10 + im[10] * r20) * sh;
		f32 m21 = (im[2] * r01 + im[6] * r11 + im[10] * r21) * sh;
		f32 m22 = (im[2] * r02 + im[6] * r12 + im[10] * r22) * sh;
		f32 px = r[0] + jx, py = r[1] + jy, pz = r[2] + jz;
		f32 tx = im[0] * px + im[4] * py + im[8] * pz + im[12];
		f32 ty = im[1] * px + im[5] * py + im[9] * pz + im[13];
		f32 tz = im[2] * px + im[6] * py + im[10] * pz + im[14];

		// Combined normal transform: nm * R
		f32 n00 = nm[0] * r00 + nm[4] * r10 + nm[8] * r20;
		f32 n01 = nm[0] * r01 + nm[4] * r11 + nm[8] * r21;
		f32 n02 = nm[0] * r02 + nm[4] * r12 + nm[8] * r22;
		f32 n10 = nm[1] * r00 + nm[5] * r10 + nm[9] * r20;
		f32 n11 = nm[1] * r01 + nm[5] * r11 + nm[9] * r21;
		f32 n12 = nm[1] * r02 + nm[5] * r12 + nm[9] * r22;
		f32 n20 = nm[2] * r00 + nm[6] * r10 + nm[10] * r20;
		f32 n21 = nm[2] * r01 + nm[6] * r11 + nm[10] * r21;
		f32 n22 = nm[2] * r02 + nm[6] * r12 + nm[10] * r22;

		const f32 *cp = fr->cpos + vs * 3;
		const f32 *cn = fr->cnor + vs * 3;
		f32       *dp = job->op + vo * 3;
		f32       *dn = job->on + vo * 3;
		i32        vc = ve - vs;
		for (i32 v = 0; v < vc; v++) {
			f32 vx = cp[v * 3], vy = cp[v * 3 + 1], vz = cp[v * 3 + 2];
			dp[v * 3]     = m00 * vx + m01 * vy + m02 * vz + tx;
			dp[v * 3 + 1] = m10 * vx + m11 * vy + m12 * vz + ty;
			dp[v * 3 + 2] = m20 * vx + m21 * vy + m22 * vz + tz;
			f32 nx = cn[v * 3], ny = cn[v * 3 + 1], nz = cn[v * 3 + 2];
			f32 ox = n00 * nx + n01 * ny + n02 * nz;
			f32 oy = n10 * nx + n11 * ny + n12 * nz;
			f32 oz = n20 * nx + n21 * ny + n22 * nz;
			if (nn) {
				f32 nl = sqrtf(ox * ox + oy * oy + oz * oz);
				if (nl > 1e-8f) {
					f32 invl = 1.0f / nl;
					ox *= invl;
					oy *= invl;
					oz *= invl;
				}
			}
			dn[v * 3]     = ox;
			dn[v * 3 + 1] = oy;
			dn[v * 3 + 2] = oz;
		}
		memcpy(job->ot + vo * 2, fr->ctex + vs * 2, (size_t)vc * 2 * sizeof(f32));
		u32       *di = job->oi + job->i_off[p];
		const u32 *ci = fr->cind + is;
		i32        ic = ie - is;
		u32        uv = (u32)vo;
		for (i32 i = 0; i < ic; i++) {
			di[i] = uv + ci[i];
		}
	}
}

mesh_geo_t *mesh_fracture_node_eval(ui_node_t *node) {
	mesh_geo_t    *in = nodes_mesh_eval_input(node, 0);
	mesh_object_t *o  = nodes_mesh_eval_object;
	if (in->index_count == 0 || o == NULL) {
		return in;
	}
	nodes_mesh_eval_reads_frame = true;

	f32             *frm;
	mesh_fracture_t *fr    = sim_world_fracture(o->base->uid, node->id, &frm);
	i32              frame = tab_timeline_selected_frame;
	if (fr == NULL || fr->nt != in->index_count / 3 || fr->nv != in->vertex_count) {
		return in; // Not simulated yet
	}
	i32  np       = fr->np;
	bool released = false;
	for (i32 p = 0; p < np && !released; p++) {
		released = frm[p * FRACTURE_PS + 7] > 0.5f;
	}
	if (frame < fr->start && !released) {
		return in;
	}

	mat4_t m = o->base->transform->world;

	// Fast mesh assembly from pre-built chunks (both Solid and Shell modes)
	if (fr->cpos != NULL) {
		i32 *v_off = malloc(sizeof(i32) * (size_t)np);
		i32 *i_off = malloc(sizeof(i32) * (size_t)np);
		i32  tot_v = 0, tot_i = 0;
		for (i32 p = 0; p < np; p++) {
			if (p >= fr->np_main && frm[p * FRACTURE_PS + 7] < 0.5f) {
				v_off[p] = -1;
				i_off[p] = -1;
				continue; // Hide unspawned debris
			}
			v_off[p] = tot_v;
			i_off[p] = tot_i;
			tot_v += fr->cv_start[p + 1] - fr->cv_start[p];
			tot_i += fr->ci_start[p + 1] - fr->ci_start[p];
		}
		mesh_geo_t *g     = ops_geo_create_uninit(tot_v, tot_i);
		mat4_t      inv_m = mat4_inv(m);
		mat4_t      nm    = mat4_transpose3(m);
		f32         c0    = nm.m[0] * nm.m[0] + nm.m[1] * nm.m[1] + nm.m[2] * nm.m[2];
		f32         c1    = nm.m[4] * nm.m[4] + nm.m[5] * nm.m[5] + nm.m[6] * nm.m[6];
		f32         c2    = nm.m[8] * nm.m[8] + nm.m[9] * nm.m[9] + nm.m[10] * nm.m[10];
		bool        nn    = fabsf(c0 - 1.0f) > 1e-4f || fabsf(c1 - 1.0f) > 1e-4f || fabsf(c2 - 1.0f) > 1e-4f;

		i32 threads = tot_v >= 32768 ? iron_hardware_threads() : 1;
		if (threads > FRACTURE_ASM_MAX_THREADS) {
			threads = FRACTURE_ASM_MAX_THREADS;
		}
		if (threads > np) {
			threads = np;
		}
		if (threads <= 1) {
			fracture_asm_job_t job = {fr, frm, v_off, i_off, g->pos, g->nor, g->tex, g->ind, inv_m, nm, frame, 0, np, nn};
			fracture_asm_worker(&job);
		}
		else {
			fracture_asm_job_t jobs[FRACTURE_ASM_MAX_THREADS];
			iron_thread_t      workers[FRACTURE_ASM_MAX_THREADS];
			i32                p_cur = 0;
			for (i32 ti = 0; ti < threads; ti++) {
				i32 target = (i32)((i64)tot_v * (ti + 1) / threads);
				i32 p_end  = ti == threads - 1 ? np : p_cur;
				while (p_end < np && (v_off[p_end] < 0 || v_off[p_end] < target)) {
					p_end++;
				}
				jobs[ti] = (fracture_asm_job_t){fr, frm, v_off, i_off, g->pos, g->nor, g->tex, g->ind, inv_m, nm, frame, p_cur, p_end, nn};
				p_cur    = p_end;
				if (ti > 0) {
					iron_thread_init(&workers[ti], fracture_asm_worker, &jobs[ti]);
				}
			}
			fracture_asm_worker(&jobs[0]);
			for (i32 ti = 1; ti < threads; ti++) {
				iron_thread_wait_and_destroy(&workers[ti]);
			}
		}
		free(v_off);
		free(i_off);
		ops_geo_free(in);
		if (mat4_determinant(inv_m) < 0.0f) {
			nodes_mesh_geo_flip(g);
		}
		return g;
	}

	// Shell mode (backward compatible)
	nodes_mesh_geo_transform(in, m);
	i32  nt     = fr->nt;
	f32 *ip     = in->pos;
	f32 *inn    = in->nor;
	f32 *it     = in->tex;
	u32 *ii     = in->ind;
	f32 *pc     = fr->pc;
	i32 *pid    = fr->pid;
	f32  shrink = fr->shrink;
	f32 *th     = fr->th;

	mesh_geo_t *g  = ops_geo_create(nt * 18, nt * 24);
	f32        *op = g->pos;
	f32        *ot = g->tex;
	f32        *on = g->nor;
	u32        *oi = g->ind;
	for (i32 t = 0; t < nt; t++) {
		i32 vb = t * 18;
		for (i32 k = 0; k < 3; k++) {
			i32 s = ii[t * 3 + k];
			f32 x = ip[s * 3], y = ip[s * 3 + 1], z = ip[s * 3 + 2];
			f32 ix = x - inn[s * 3] * th[s], iy = y - inn[s * 3 + 1] * th[s], iz = z - inn[s * 3 + 2] * th[s];
			i32 kn               = k == 2 ? 0 : k + 1;
			i32 j                = k + 3;
			op[(vb + k) * 3]     = x;
			op[(vb + k) * 3 + 1] = y;
			op[(vb + k) * 3 + 2] = z;
			op[(vb + j) * 3]     = ix;
			op[(vb + j) * 3 + 1] = iy;
			op[(vb + j) * 3 + 2] = iz;
			ot[(vb + k) * 2]     = it[s * 2];
			ot[(vb + k) * 2 + 1] = it[s * 2 + 1];
			ot[(vb + j) * 2]     = it[s * 2];
			ot[(vb + j) * 2 + 1] = it[s * 2 + 1];
			for (i32 a = 0; a < 3; a++) {
				on[(vb + k) * 3 + a] = inn[s * 3 + a];
				on[(vb + j) * 3 + a] = -inn[s * 3 + a];
			}
			i32 w               = vb + 6 + k * 4;
			i32 s2              = ii[t * 3 + kn];
			op[w * 3]           = x;
			op[w * 3 + 1]       = y;
			op[w * 3 + 2]       = z;
			op[(w + 1) * 3]     = ip[s2 * 3];
			op[(w + 1) * 3 + 1] = ip[s2 * 3 + 1];
			op[(w + 1) * 3 + 2] = ip[s2 * 3 + 2];
			op[(w + 2) * 3]     = ix;
			op[(w + 2) * 3 + 1] = iy;
			op[(w + 2) * 3 + 2] = iz;
			op[(w + 3) * 3]     = ip[s2 * 3] - inn[s2 * 3] * th[s2];
			op[(w + 3) * 3 + 1] = ip[s2 * 3 + 1] - inn[s2 * 3 + 1] * th[s2];
			op[(w + 3) * 3 + 2] = ip[s2 * 3 + 2] - inn[s2 * 3 + 2] * th[s2];
			f32 e1x = op[(w + 2) * 3] - x, e1y = op[(w + 2) * 3 + 1] - y, e1z = op[(w + 2) * 3 + 2] - z;
			f32 e2x = op[(w + 1) * 3] - x, e2y = op[(w + 1) * 3 + 1] - y, e2z = op[(w + 1) * 3 + 2] - z;
			f32 nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
			f32 nl              = fmaxf(sqrtf(nx * nx + ny * ny + nz * nz), 0.000001f);
			f32 eu              = it[s2 * 2] - it[s * 2];
			f32 ev              = it[s2 * 2 + 1] - it[s * 2 + 1];
			ot[w * 2]           = it[s * 2];
			ot[w * 2 + 1]       = it[s * 2 + 1];
			ot[(w + 1) * 2]     = it[s2 * 2];
			ot[(w + 1) * 2 + 1] = it[s2 * 2 + 1];
			ot[(w + 2) * 2]     = it[s * 2] - ev * 0.5f;
			ot[(w + 2) * 2 + 1] = it[s * 2 + 1] + eu * 0.5f;
			ot[(w + 3) * 2]     = it[s2 * 2] - ev * 0.5f;
			ot[(w + 3) * 2 + 1] = it[s2 * 2 + 1] + eu * 0.5f;
			for (i32 q = 0; q < 4; q++) {
				on[(w + q) * 3]     = nx / nl;
				on[(w + q) * 3 + 1] = ny / nl;
				on[(w + q) * 3 + 2] = nz / nl;
			}
			i32 ib     = t * 24 + 6 + k * 6;
			oi[ib]     = w;
			oi[ib + 1] = w + 2;
			oi[ib + 2] = w + 1;
			oi[ib + 3] = w + 1;
			oi[ib + 4] = w + 2;
			oi[ib + 5] = w + 3;
		}
		oi[t * 24]     = vb;
		oi[t * 24 + 1] = vb + 1;
		oi[t * 24 + 2] = vb + 2;
		oi[t * 24 + 3] = vb + 3;
		oi[t * 24 + 4] = vb + 5;
		oi[t * 24 + 5] = vb + 4;
	}

	f32 *jit = calloc(np * 3, sizeof(f32));
	for (i32 p = 0; p < np; p++) {
		f32 pre = fr->t0[p] - frame;
		if (frm[p * FRACTURE_PS + 7] < 0.5f && pre > 0.0f && pre < 8.0f) {
			f32 amp        = 0.006f * (1.0f - pre / 8.0f);
			jit[p * 3]     = (fracture_rnd(fr, p * 1.3f + frame * 0.71f) - 0.5f) * amp;
			jit[p * 3 + 1] = (fracture_rnd(fr, p * 2.9f + frame * 0.37f) - 0.5f) * amp;
			jit[p * 3 + 2] = (fracture_rnd(fr, p * 3.7f + frame * 0.53f) - 0.5f) * amp;
		}
	}
	f32 ov[3];
	for (i32 v = 0; v < nt * 18; v++) {
		i32  p = pid[v / 18];
		f32 *r = frm + p * FRACTURE_PS;
		fracture_qrot(r + 3, (op[v * 3] - pc[p * 4]) * shrink, (op[v * 3 + 1] - pc[p * 4 + 1]) * shrink, (op[v * 3 + 2] - pc[p * 4 + 2]) * shrink, ov);
		op[v * 3]     = ov[0] + r[0] + jit[p * 3];
		op[v * 3 + 1] = ov[1] + r[1] + jit[p * 3 + 1];
		op[v * 3 + 2] = ov[2] + r[2] + jit[p * 3 + 2];
		fracture_qrot(r + 3, on[v * 3], on[v * 3 + 1], on[v * 3 + 2], ov);
		on[v * 3]     = ov[0];
		on[v * 3 + 1] = ov[1];
		on[v * 3 + 2] = ov[2];
	}
	free(jit);
	ops_geo_free(in);
	nodes_mesh_geo_transform(g, mat4_inv(m));
	return g;
}

i32 mesh_fracture_chunk_count(mesh_fracture_t *fr) {
	return fr != NULL ? fr->np : 0;
}

bool mesh_fracture_is_solid(mesh_fracture_t *fr) {
	return fr != NULL && fr->cpos != NULL;
}

bool mesh_fracture_any_released(mesh_fracture_t *fr, const f32 *frm) {
	if (fr == NULL || frm == NULL) {
		return false;
	}
	for (i32 p = 0; p < fr->np; ++p) {
		if (frm[p * FRACTURE_PS + 7] > 0.5f) {
			return true;
		}
	}
	return false;
}

bool mesh_fracture_chunk_mesh(mesh_fracture_t *fr, i32 p, const f32 **pos, const f32 **nor, const f32 **tex, const u32 **ind, i32 *vc, i32 *ic) {
	if (fr == NULL || fr->cpos == NULL || p < 0 || p >= fr->np) {
		return false;
	}
	i32 vs = fr->cv_start[p], ve = fr->cv_start[p + 1];
	i32 is = fr->ci_start[p], ie = fr->ci_start[p + 1];
	*pos = fr->cpos + vs * 3;
	*nor = fr->cnor + vs * 3;
	*tex = fr->ctex + vs * 2;
	*ind = fr->cind + is;
	*vc  = ve - vs;
	*ic  = ie - is;
	return *vc > 0 && *ic >= 3;
}

bool mesh_fracture_shell_build(mesh_fracture_t *fr, mesh_object_t *o, ui_node_t *node, f32 **out_pos, f32 **out_nor, f32 **out_tex, u32 **out_ind,
                               i32 **out_vstart, i32 **out_istart) {
	if (fr == NULL || o == NULL || node == NULL || fr->pid == NULL || fr->th == NULL) {
		return false;
	}
	mesh_nodes_t *slot = nodes_mesh_get(o, false);
	if (slot == NULL) {
		return false;
	}
	nodes_mesh_eval_canvas      = slot->canvas;
	nodes_mesh_eval_slot        = slot;
	nodes_mesh_eval_object      = o;
	nodes_mesh_eval_unwrap      = false;
	nodes_mesh_eval_depth       = 0;
	nodes_mesh_eval_reads_frame = false;
	nodes_mesh_group_reset_eval();
	mesh_geo_t *in         = nodes_mesh_eval_input(node, 0);
	nodes_mesh_eval_object = NULL;
	mesh_image_node_clear();
	if (in == NULL || in->index_count / 3 != fr->nt || in->vertex_count != fr->nv) {
		if (in != NULL) {
			ops_geo_free(in);
		}
		return false;
	}
	nodes_mesh_geo_transform(in, o->base->transform->world);

	i32  np     = fr->np;
	i32  nt     = fr->nt;
	i32 *pid    = fr->pid;
	i32 *counts = calloc((size_t)np, sizeof(i32));
	for (i32 t = 0; t < nt; ++t) {
		if (pid[t] >= 0 && pid[t] < np) {
			counts[pid[t]]++;
		}
	}
	i32 *vs = malloc((size_t)(np + 1) * sizeof(i32));
	i32 *is = malloc((size_t)(np + 1) * sizeof(i32));
	i32 *vc = calloc((size_t)np, sizeof(i32));
	i32 *ic = calloc((size_t)np, sizeof(i32));
	vs[0]   = 0;
	is[0]   = 0;
	for (i32 p = 0; p < np; ++p) {
		vs[p + 1] = vs[p] + counts[p] * 18;
		is[p + 1] = is[p] + counts[p] * 24;
	}
	i32  tot_v = vs[np];
	i32  tot_i = is[np];
	f32 *op    = malloc((size_t)tot_v * 3 * sizeof(f32) + 1);
	f32 *on    = malloc((size_t)tot_v * 3 * sizeof(f32) + 1);
	f32 *ot    = malloc((size_t)tot_v * 2 * sizeof(f32) + 1);
	u32 *oi    = malloc((size_t)tot_i * sizeof(u32) + 1);

	f32 *ip  = in->pos;
	f32 *inn = in->nor;
	f32 *it  = in->tex;
	u32 *ii  = in->ind;
	f32 *pc  = fr->pc;
	f32 *th  = fr->th;
	for (i32 t = 0; t < nt; ++t) {
		i32 p = pid[t];
		if (p < 0 || p >= np) {
			continue;
		}
		f32 cx = pc[p * 4], cy = pc[p * 4 + 1], cz = pc[p * 4 + 2];
		i32 lv = vc[p];
		i32 gv = vs[p] + lv;
		i32 gi = is[p] + ic[p];
		vc[p] += 18;
		ic[p] += 24;

		for (i32 k = 0; k < 3; ++k) {
			i32 s = (i32)ii[t * 3 + k];
			f32 x = ip[s * 3] - cx, y = ip[s * 3 + 1] - cy, z = ip[s * 3 + 2] - cz;
			f32 ix = x - inn[s * 3] * th[s], iy = y - inn[s * 3 + 1] * th[s], iz = z - inn[s * 3 + 2] * th[s];
			i32 kn               = k == 2 ? 0 : k + 1;
			i32 j                = k + 3;
			op[(gv + k) * 3]     = x;
			op[(gv + k) * 3 + 1] = y;
			op[(gv + k) * 3 + 2] = z;
			op[(gv + j) * 3]     = ix;
			op[(gv + j) * 3 + 1] = iy;
			op[(gv + j) * 3 + 2] = iz;
			ot[(gv + k) * 2]     = it[s * 2];
			ot[(gv + k) * 2 + 1] = it[s * 2 + 1];
			ot[(gv + j) * 2]     = it[s * 2];
			ot[(gv + j) * 2 + 1] = it[s * 2 + 1];
			for (i32 a = 0; a < 3; ++a) {
				on[(gv + k) * 3 + a] = inn[s * 3 + a];
				on[(gv + j) * 3 + a] = -inn[s * 3 + a];
			}
			i32 w  = gv + 6 + k * 4;
			i32 lw = lv + 6 + k * 4;
			i32 s2 = (i32)ii[t * 3 + kn];
			f32 x2 = ip[s2 * 3] - cx, y2 = ip[s2 * 3 + 1] - cy, z2 = ip[s2 * 3 + 2] - cz;
			op[w * 3]           = x;
			op[w * 3 + 1]       = y;
			op[w * 3 + 2]       = z;
			op[(w + 1) * 3]     = x2;
			op[(w + 1) * 3 + 1] = y2;
			op[(w + 1) * 3 + 2] = z2;
			op[(w + 2) * 3]     = ix;
			op[(w + 2) * 3 + 1] = iy;
			op[(w + 2) * 3 + 2] = iz;
			op[(w + 3) * 3]     = x2 - inn[s2 * 3] * th[s2];
			op[(w + 3) * 3 + 1] = y2 - inn[s2 * 3 + 1] * th[s2];
			op[(w + 3) * 3 + 2] = z2 - inn[s2 * 3 + 2] * th[s2];
			f32 e1x = op[(w + 2) * 3] - x, e1y = op[(w + 2) * 3 + 1] - y, e1z = op[(w + 2) * 3 + 2] - z;
			f32 e2x = x2 - x, e2y = y2 - y, e2z = z2 - z;
			f32 nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
			f32 nl              = fmaxf(sqrtf(nx * nx + ny * ny + nz * nz), 0.000001f);
			f32 eu              = it[s2 * 2] - it[s * 2];
			f32 ev              = it[s2 * 2 + 1] - it[s * 2 + 1];
			ot[w * 2]           = it[s * 2];
			ot[w * 2 + 1]       = it[s * 2 + 1];
			ot[(w + 1) * 2]     = it[s2 * 2];
			ot[(w + 1) * 2 + 1] = it[s2 * 2 + 1];
			ot[(w + 2) * 2]     = it[s * 2] - ev * 0.5f;
			ot[(w + 2) * 2 + 1] = it[s * 2 + 1] + eu * 0.5f;
			ot[(w + 3) * 2]     = it[s2 * 2] - ev * 0.5f;
			ot[(w + 3) * 2 + 1] = it[s2 * 2 + 1] + eu * 0.5f;
			for (i32 q = 0; q < 4; ++q) {
				on[(w + q) * 3]     = nx / nl;
				on[(w + q) * 3 + 1] = ny / nl;
				on[(w + q) * 3 + 2] = nz / nl;
			}
			i32 ib     = gi + 6 + k * 6;
			oi[ib]     = (u32)lw;
			oi[ib + 1] = (u32)(lw + 2);
			oi[ib + 2] = (u32)(lw + 1);
			oi[ib + 3] = (u32)(lw + 1);
			oi[ib + 4] = (u32)(lw + 2);
			oi[ib + 5] = (u32)(lw + 3);
		}
		oi[gi]     = (u32)lv;
		oi[gi + 1] = (u32)(lv + 1);
		oi[gi + 2] = (u32)(lv + 2);
		oi[gi + 3] = (u32)(lv + 3);
		oi[gi + 4] = (u32)(lv + 5);
		oi[gi + 5] = (u32)(lv + 4);
	}
	free(counts);
	free(vc);
	free(ic);
	ops_geo_free(in);

	*out_pos    = op;
	*out_nor    = on;
	*out_tex    = ot;
	*out_ind    = oi;
	*out_vstart = vs;
	*out_istart = is;
	return true;
}

void mesh_fracture_chunk_world_mat(mesh_fracture_t *fr, const f32 *frm, i32 p, i32 frame, bool any_released, mat4_t *out_mat, bool *out_hidden) {
	const f32 *r      = frm + p * FRACTURE_PS;
	bool       solid  = fr->mode == FRACTURE_MODE_SOLID && fr->cpos != NULL;
	bool       hidden = solid && p >= fr->np_main && r[7] < 0.5f;
	*out_hidden       = hidden;
	if (hidden) {
		*out_mat = (mat4_t){.m = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, r[0], r[1], r[2], 1.0f}};
		return;
	}
	f32 sh = (solid && p >= fr->np_main) ? 1.0f : ((frame < fr->start && !any_released) ? 1.0f : fr->shrink);
	f32 jx = 0.0f, jy = 0.0f, jz = 0.0f;
	if ((!solid || p < fr->np_main) && r[7] < 0.5f) {
		f32 pre = fr->t0[p] - frame;
		f32 win = solid ? 10.0f : 8.0f;
		if (pre > 0.0f && pre < win) {
			f32 amp = (solid ? 0.004f : 0.006f) * (1.0f - pre / win);
			jx      = (fracture_rnd(fr, p * 1.3f + frame * 0.71f) - 0.5f) * amp;
			jy      = (fracture_rnd(fr, p * 2.9f + frame * 0.37f) - 0.5f) * amp;
			jz      = (fracture_rnd(fr, p * 3.7f + frame * 0.53f) - 0.5f) * amp;
		}
	}
	f32 qx = r[3], qy = r[4], qz = r[5], qw = r[6];
	f32 r00 = 1.0f - 2.0f * (qy * qy + qz * qz), r01 = 2.0f * (qx * qy - qw * qz), r02 = 2.0f * (qx * qz + qw * qy);
	f32 r10 = 2.0f * (qx * qy + qw * qz), r11 = 1.0f - 2.0f * (qx * qx + qz * qz), r12 = 2.0f * (qy * qz - qw * qx);
	f32 r20 = 2.0f * (qx * qz - qw * qy), r21 = 2.0f * (qy * qz + qw * qx), r22 = 1.0f - 2.0f * (qx * qx + qy * qy);

	out_mat->m[0]  = r00 * sh;
	out_mat->m[1]  = r10 * sh;
	out_mat->m[2]  = r20 * sh;
	out_mat->m[3]  = 0.0f;
	out_mat->m[4]  = r01 * sh;
	out_mat->m[5]  = r11 * sh;
	out_mat->m[6]  = r21 * sh;
	out_mat->m[7]  = 0.0f;
	out_mat->m[8]  = r02 * sh;
	out_mat->m[9]  = r12 * sh;
	out_mat->m[10] = r22 * sh;
	out_mat->m[11] = 0.0f;
	out_mat->m[12] = r[0] + jx;
	out_mat->m[13] = r[1] + jy;
	out_mat->m[14] = r[2] + jz;
	out_mat->m[15] = 1.0f;
}

void mesh_fracture_node_init() {
	ui_node_t *n = nodes_mesh_def(nodes_mesh_modifier, _tr("Fracture"), "MESH_FRACTURE", 0xff4982a0, "MESH");
	nodes_mesh_def_mesh(n);
	nodes_mesh_def_value(n, _tr("Pieces"), 100, 1, 2000, 1);
	nodes_mesh_def_value(n, _tr("Start Frame"), 20, 0, 250, 1);
	nodes_mesh_def_value(n, _tr("Collapse Frames"), 90, 0, 250, 1);
	nodes_mesh_def_value(n, _tr("Blast"), 0.6, 0.0, 10.0, 100);
	nodes_mesh_def_value(n, _tr("Spin"), 2.0, 0.0, 10.0, 100);
	nodes_mesh_def_value(n, _tr("Thickness"), 0.1, 0.001, 1.0, 1000);
	nodes_mesh_def_value(n, _tr("Gap"), 0.02, 0.0, 0.5, 1000);
	nodes_mesh_def_value(n, _tr("Seed"), 1, 0, 100, 1);
	nodes_mesh_def_value(n, _tr("Roughness"), 0.35, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Debris"), 0.5, 0.0, 1.0, 100);
	nodes_mesh_def_value(n, _tr("Shift"), 0.0, 0.0, 2.0, 100);
	nodes_mesh_def_value(n, _tr("Direction"), 0.0, 0.0, 360.0, 10);
	nodes_mesh_def_button(n, _tr("Mode"), "ENUM", 0, "Solid\nShell");
	nodes_mesh_def_button(n, _tr("Collapse"), "ENUM", 0, "Bottom Up\nTop Down\nRadial\nImpact");
	any_map_set(nodes_mesh_node_evals, "MESH_FRACTURE", mesh_fracture_node_eval);
}
