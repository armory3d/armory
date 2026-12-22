#include "../global.h"

// Skinned mesh blob: rest mesh, 4 bone weights per vertex and bone skinning matrices
// Layout, 4-byte aligned:
//   ops_skin_header_t, name (name_len bytes padded to 4),
//   f32 pos[vc * 3], f32 nor[vc * 3], f32 tex[vc * 2], u32 ind[ic], u16 joints[vc * 4], f32 weights[vc * 4],
//   f32 mats[frames * joints * 12] (3 rows of 4 per bone)
// Trailing bone section:
//   u32 magic ("BONE"), i32 parents[joints], f32 heads[joints * 3], f32 tails[joints * 3] (rest pose, object space)
// Optional trailing bone names section (after BONE):
//   u32 magic ("NAME"), u32 names_len, char names[names_len] (null-separated, padded to 4)

#define OPS_SKIN_MAGIC   0x4e494b53 // "SKIN"
#define OPS_SKIN_VERSION 1
#define OPS_SKIN_BONES   0x454e4f42 // "BONE"
#define OPS_SKIN_NAMES   0x454d414e // "NAME"
#define OPS_SKIN_LINK    0x4b4e494c // "LINK"
#define OPS_SKIN_RIG     0x32474952 // "RIG2"

static u32 ops_skin_pad4(u32 n) {
	return (n + 3) & ~3u;
}

u32 ops_skin_size(u32 vc, u32 ic, u32 jc, u32 fc, u32 name_len) {
	return sizeof(ops_skin_header_t) + ops_skin_pad4(name_len) + vc * (3 + 3 + 2) * 4 + ic * 4 + vc * 4 * 2 + vc * 4 * 4 + fc * jc * 12 * 4;
}

bool ops_skin_view(buffer_t *blob, ops_skin_view_t *v) {
	if (blob == NULL || blob->length < sizeof(ops_skin_header_t)) {
		return false;
	}
	ops_skin_header_t *h = (ops_skin_header_t *)blob->buffer;
	if (h->magic != OPS_SKIN_MAGIC || h->version != OPS_SKIN_VERSION ||
	    blob->length < ops_skin_size(h->vertex_count, h->index_count, h->joint_count, h->frame_count, h->name_len)) {
		return false;
	}
	u8 *p   = blob->buffer + sizeof(ops_skin_header_t);
	v->h    = h;
	v->name = (char *)p;
	p += ops_skin_pad4(h->name_len);
	v->pos = (f32 *)p;
	p += h->vertex_count * 3 * 4;
	v->nor = (f32 *)p;
	p += h->vertex_count * 3 * 4;
	v->tex = (f32 *)p;
	p += h->vertex_count * 2 * 4;
	v->ind = (u32 *)p;
	p += h->index_count * 4;
	v->joints = (u16 *)p;
	p += h->vertex_count * 4 * 2;
	v->weights = (f32 *)p;
	p += h->vertex_count * 4 * 4;
	v->mats           = (f32 *)p;
	v->parents        = NULL;
	v->heads          = NULL;
	v->tails          = NULL;
	v->bone_names     = NULL;
	v->bone_names_len = 0;
	u32 size          = ops_skin_size(h->vertex_count, h->index_count, h->joint_count, h->frame_count, h->name_len);
	u32 bones_end     = size;
	if (blob->length >= size + 4 + h->joint_count * 7 * 4 && *(u32 *)(blob->buffer + size) == OPS_SKIN_BONES) {
		p          = blob->buffer + size + 4;
		v->parents = (i32 *)p;
		v->heads   = (f32 *)(p + h->joint_count * 4);
		v->tails   = (f32 *)(p + h->joint_count * 4 * 4);
		bones_end  = size + 4 + h->joint_count * 7 * 4;
	}
	if (blob->length >= bones_end + 8 && *(u32 *)(blob->buffer + bones_end) == OPS_SKIN_NAMES) {
		u32 nlen = *(u32 *)(blob->buffer + bones_end + 4);
		if (blob->length >= bones_end + 8 + nlen) {
			v->bone_names     = (char *)(blob->buffer + bones_end + 8);
			v->bone_names_len = nlen;
		}
	}
	return true;
}

bool ops_skin_blob_is_link(buffer_t *blob, u32 *out_source) {
	if (blob == NULL || blob->length != 8 || *(u32 *)blob->buffer != OPS_SKIN_LINK) {
		return false;
	}
	if (out_source != NULL) {
		*out_source = ((u32 *)blob->buffer)[1];
	}
	return true;
}

buffer_t *ops_skin_blob_make_link(u32 source) {
	buffer_t *b           = buffer_create(8);
	((u32 *)b->buffer)[0] = OPS_SKIN_LINK;
	((u32 *)b->buffer)[1] = source;
	return b;
}

bool ops_skin_blob_same(buffer_t *a, buffer_t *b) {
	if (a == b) {
		return true;
	}
	if (a == NULL || b == NULL || a->length != b->length) {
		return false;
	}
	if (a->length == 0) {
		return true;
	}
	// Rig-bound blobs overwrite their single pose frame on evaluation; compare everything outside mats
	ops_skin_view_t va, vb;
	if (ops_skin_view(a, &va) && ops_skin_view(b, &vb) && va.h->frame_count == 1 && vb.h->frame_count == 1 && va.h->joint_count == vb.h->joint_count &&
	    a->length >= 8 && *(u32 *)(a->buffer + a->length - 8) == OPS_SKIN_RIG && *(u32 *)(b->buffer + b->length - 8) == OPS_SKIN_RIG) {
		size_t mats_off = (size_t)((u8 *)va.mats - a->buffer);
		size_t mats_len = (size_t)va.h->joint_count * 12 * sizeof(f32);
		if (mats_off == (size_t)((u8 *)vb.mats - b->buffer) && mats_off + mats_len <= a->length) {
			return memcmp(a->buffer, b->buffer, mats_off) == 0 &&
			       memcmp(a->buffer + mats_off + mats_len, b->buffer + mats_off + mats_len, a->length - mats_off - mats_len) == 0;
		}
	}
	return memcmp(a->buffer, b->buffer, a->length) == 0;
}

static void ops_skin_vertex(ops_skin_view_t *v, f32 *fm, i32 i, f32 *op, f32 *on) {
	f32 *p   = &v->pos[i * 3];
	f32 *n   = &v->nor[i * 3];
	f32  sum = 0.0f;
	op[0] = op[1] = op[2] = 0.0f;
	on[0] = on[1] = on[2] = 0.0f;
	for (i32 k = 0; k < 4; ++k) {
		f32 w = v->weights[i * 4 + k];
		u32 j = v->joints[i * 4 + k];
		if (w == 0.0f || j >= v->h->joint_count) {
			continue;
		}
		f32 *m = &fm[j * 12];
		for (i32 r = 0; r < 3; ++r) {
			op[r] += w * (m[r * 4] * p[0] + m[r * 4 + 1] * p[1] + m[r * 4 + 2] * p[2] + m[r * 4 + 3]);
			on[r] += w * (m[r * 4] * n[0] + m[r * 4 + 1] * n[1] + m[r * 4 + 2] * n[2]);
		}
		sum += w;
	}
	if (sum == 0.0f) {
		// Unweighted vertices stay in the rest pose
		memcpy(op, p, sizeof(f32) * 3);
		memcpy(on, n, sizeof(f32) * 3);
	}
	f32 l = sqrtf(on[0] * on[0] + on[1] * on[1] + on[2] * on[2]);
	if (l > 1e-6f) {
		on[0] /= l;
		on[1] /= l;
		on[2] /= l;
	}
}

#define OPS_SKIN_MAX_THREADS 16

typedef struct {
	const ops_skin_view_t *v;
	const f32             *fm;
	i16                   *posa;
	i16                   *nora;
	f32                    inv;
	u32                    start;
	u32                    end;
	f32                    mx;
} ops_skin_job_t;

static void ops_skin_pack_worker(void *param) {
	ops_skin_job_t *job     = (ops_skin_job_t *)param;
	const f32      *pos     = job->v->pos;
	const f32      *nor     = job->v->nor;
	const f32      *weights = job->v->weights;
	const u16      *joints  = job->v->joints;
	const f32      *fm      = job->fm;
	u32             jc      = job->v->h->joint_count;
	i16            *posa    = job->posa;
	i16            *nora    = job->nora;
	f32             inv     = job->inv;
	f32             mx      = 0.0f;

	for (u32 i = job->start; i < job->end; ++i) {
		const f32 *p  = pos + i * 3;
		const f32 *n  = nor + i * 3;
		const f32 *ws = weights + i * 4;
		const u16 *js = joints + i * 4;
		f32        px = p[0], py = p[1], pz = p[2];
		f32        nx = n[0], ny = n[1], nz = n[2];
		f32        op0, op1, op2, on0, on1, on2;

		f32 w0 = ws[0], w1 = ws[1], w2 = ws[2], w3 = ws[3];
		u32 j0 = js[0];
		if (w1 == 0.0f && w2 == 0.0f && w3 == 0.0f && w0 != 0.0f && j0 < jc) {
			const f32 *m = fm + j0 * 12;
			op0          = w0 * (m[0] * px + m[1] * py + m[2] * pz + m[3]);
			op1          = w0 * (m[4] * px + m[5] * py + m[6] * pz + m[7]);
			op2          = w0 * (m[8] * px + m[9] * py + m[10] * pz + m[11]);
			on0          = w0 * (m[0] * nx + m[1] * ny + m[2] * nz);
			on1          = w0 * (m[4] * nx + m[5] * ny + m[6] * nz);
			on2          = w0 * (m[8] * nx + m[9] * ny + m[10] * nz);
		}
		else {
			f32 sum = 0.0f;
			op0 = op1 = op2 = 0.0f;
			on0 = on1 = on2 = 0.0f;
			for (i32 k = 0; k < 4; ++k) {
				f32 w = ws[k];
				u32 j = js[k];
				if (w == 0.0f || j >= jc) {
					continue;
				}
				const f32 *m = fm + j * 12;
				op0 += w * (m[0] * px + m[1] * py + m[2] * pz + m[3]);
				op1 += w * (m[4] * px + m[5] * py + m[6] * pz + m[7]);
				op2 += w * (m[8] * px + m[9] * py + m[10] * pz + m[11]);
				on0 += w * (m[0] * nx + m[1] * ny + m[2] * nz);
				on1 += w * (m[4] * nx + m[5] * ny + m[6] * nz);
				on2 += w * (m[8] * nx + m[9] * ny + m[10] * nz);
				sum += w;
			}
			if (sum == 0.0f) {
				op0 = px;
				op1 = py;
				op2 = pz;
				on0 = nx;
				on1 = ny;
				on2 = nz;
			}
		}

		f32 l2 = on0 * on0 + on1 * on1 + on2 * on2;
		f32 ns = l2 > 1e-12f ? (32767.0f / sqrtf(l2)) : 32767.0f;
		f32 ax = fabsf(op0), ay = fabsf(op1), az = fabsf(op2);
		f32 vm = ax > ay ? ax : ay;
		if (az > vm) {
			vm = az;
		}
		if (vm > mx) {
			mx = vm;
		}
		posa[i * 4]     = (i16)(op0 * inv);
		posa[i * 4 + 1] = (i16)(op1 * inv);
		posa[i * 4 + 2] = (i16)(op2 * inv);
		posa[i * 4 + 3] = (i16)(on2 * ns);
		nora[i * 2]     = (i16)(on0 * ns);
		nora[i * 2 + 1] = (i16)(on1 * ns);
	}
	job->mx = mx;
}

static f32 ops_skin_pack_pass(ops_skin_view_t *v, f32 *fm, i16 *posa, i16 *nora, f32 inv) {
	u32 vc      = v->h->vertex_count;
	i32 threads = vc >= 32768 ? iron_hardware_threads() : 1;
	if (threads > OPS_SKIN_MAX_THREADS) {
		threads = OPS_SKIN_MAX_THREADS;
	}
	if (threads <= 1) {
		ops_skin_job_t job = {v, fm, posa, nora, inv, 0, vc, 0.0f};
		ops_skin_pack_worker(&job);
		return job.mx;
	}
	ops_skin_job_t jobs[OPS_SKIN_MAX_THREADS];
	iron_thread_t  workers[OPS_SKIN_MAX_THREADS];
	for (i32 ti = 0; ti < threads; ++ti) {
		u32 s    = (u32)((u64)vc * (u64)ti / (u64)threads);
		u32 e    = (u32)((u64)vc * (u64)(ti + 1) / (u64)threads);
		jobs[ti] = (ops_skin_job_t){v, fm, posa, nora, inv, s, e, 0.0f};
		if (ti > 0) {
			iron_thread_init(&workers[ti], ops_skin_pack_worker, &jobs[ti]);
		}
	}
	ops_skin_pack_worker(&jobs[0]);
	f32 mx = jobs[0].mx;
	for (i32 ti = 1; ti < threads; ++ti) {
		iron_thread_wait_and_destroy(&workers[ti]);
		if (jobs[ti].mx > mx) {
			mx = jobs[ti].mx;
		}
	}
	return mx;
}

static void ops_skin_pack(ops_skin_view_t *v, f32 *fm, i16 *posa, i16 *nora) {
	f32 mx = ops_skin_pack_pass(v, fm, posa, nora, 32767.0f / v->h->scale_pos);
	// Posed out of the packed range (rig poses are not known ahead), grow and repack
	if (mx > v->h->scale_pos) {
		v->h->scale_pos = mx * 1.25f;
		ops_skin_pack_pass(v, fm, posa, nora, 32767.0f / v->h->scale_pos);
	}
}

bool ops_skin_apply(buffer_t *blob, i16_array_t *posa, i16_array_t *nora, f32 *scale_pos) {
	ops_skin_view_t v;
	if (!ops_skin_view(blob, &v) || v.h->frame_count == 0 || posa->length != v.h->vertex_count * 4 || nora->length != v.h->vertex_count * 2) {
		return false;
	}
	ops_skin_pack(&v, v.mats, posa->buffer, nora->buffer);
	*scale_pos = v.h->scale_pos;
	return true;
}

// parents, heads and tails can be NULL to leave out the bone section; bone_names can be NULL to leave out the NAME section
buffer_t *ops_skin_blob_create(char *name, i32 vc, f32 *pos, f32 *nor, f32 *tex, i32 ic, u32 *ind, u16 *joints, f32 *weights, i32 jc, i32 fc, f32 *mats,
                               i32 *parents, f32 *heads, f32 *tails, char *bone_names, u32 bone_names_len) {
	u32       name_len  = name != NULL ? (u32)strlen(name) : 0;
	u32       size      = ops_skin_size(vc, ic, jc, fc, name_len);
	bool      bones     = parents != NULL && heads != NULL && tails != NULL;
	bool      has_names = bone_names != NULL && bone_names_len > 0;
	u32       nlen_pad  = has_names ? ops_skin_pad4(bone_names_len) : 0;
	u32       bones_end = size + (bones ? 4 + jc * 7 * 4 : 0);
	buffer_t *blob      = buffer_create(bones_end + (has_names ? 8 + nlen_pad : 0));
	memset(blob->buffer, 0, blob->length);
	ops_skin_header_t *h = (ops_skin_header_t *)blob->buffer;
	h->magic             = OPS_SKIN_MAGIC;
	h->version           = OPS_SKIN_VERSION;
	h->vertex_count      = vc;
	h->index_count       = ic;
	h->joint_count       = jc;
	h->frame_count       = fc;
	h->scale_pos         = 1.0f;
	h->name_len          = name_len;
	ops_skin_view_t v;
	ops_skin_view(blob, &v);
	memcpy(v.name, name, name_len);
	memcpy(v.pos, pos, sizeof(f32) * vc * 3);
	memcpy(v.nor, nor, sizeof(f32) * vc * 3);
	memcpy(v.tex, tex, sizeof(f32) * vc * 2);
	memcpy(v.ind, ind, sizeof(u32) * ic);
	memcpy(v.joints, joints, sizeof(u16) * vc * 4);
	memcpy(v.weights, weights, sizeof(f32) * vc * 4);
	memcpy(v.mats, mats, sizeof(f32) * fc * jc * 12);
	if (bones) {
		*(u32 *)(blob->buffer + size) = OPS_SKIN_BONES;
		ops_skin_view(blob, &v);
		memcpy(v.parents, parents, sizeof(i32) * jc);
		memcpy(v.heads, heads, sizeof(f32) * jc * 3);
		memcpy(v.tails, tails, sizeof(f32) * jc * 3);
	}
	if (has_names) {
		*(u32 *)(blob->buffer + bones_end)     = OPS_SKIN_NAMES;
		*(u32 *)(blob->buffer + bones_end + 4) = nlen_pad;
		memcpy(blob->buffer + bones_end + 8, bone_names, bone_names_len);
	}

	f32 scale = 1e-6f;
	for (i32 f = 0; f < fc; ++f) {
		f32 *fm = &v.mats[(size_t)f * jc * 12];
		for (i32 i = 0; i < vc; ++i) {
			f32 p[3], n[3];
			ops_skin_vertex(&v, fm, i, p, n);
			scale = fmaxf(scale, fmaxf(fabsf(p[0]), fmaxf(fabsf(p[1]), fabsf(p[2]))));
		}
	}
	h->scale_pos = scale;
	return blob;
}

raw_mesh_t *ops_skin_raw_mesh(buffer_t *blob) {
	ops_skin_view_t v;
	if (!ops_skin_view(blob, &v)) {
		return NULL;
	}
	i32         vc  = v.h->vertex_count;
	raw_mesh_t *raw = calloc(1, sizeof(raw_mesh_t));
	raw->name       = calloc(1, v.h->name_len + 1);
	memcpy(raw->name, v.name, v.h->name_len);
	raw->posa = i16_array_create(vc * 4);
	raw->nora = i16_array_create(vc * 2);
	raw->texa = i16_array_create(vc * 2);
	raw->inda = u32_array_create(v.h->index_count);
	if (v.h->frame_count > 0) {
		ops_skin_pack(&v, v.mats, raw->posa->buffer, raw->nora->buffer);
	}
	for (i32 i = 0; i < vc * 2; ++i) {
		raw->texa->buffer[i] = (i16)(v.tex[i] * 32767.0f);
	}
	memcpy(raw->inda->buffer, v.ind, sizeof(u32) * v.h->index_count);
	raw->vertex_count = vc;
	raw->index_count  = v.h->index_count;
	raw->scale_pos    = v.h->scale_pos;
	raw->scale_tex    = 1.0f;
	raw->blob         = blob;
	return raw;
}
