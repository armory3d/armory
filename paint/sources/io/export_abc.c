
#include "../global.h"

// Minimal standalone Alembic (.abc) Ogawa exporter
// Streams the current scene simulation frame-by-frame as it runs on the timeline
// Fracture nodes export as rigid per-chunk Xform hierarchies (static chunk meshes + per-frame transforms)

#define ABC_DATA_BIT    (1ull << 63)
#define ABC_EMPTY_GROUP 0ull
#define ABC_EMPTY_DATA  ABC_DATA_BIT

// Alembic PlainOldDataType enum values
#define ABC_POD_BOOL    0
#define ABC_POD_UINT8   1
#define ABC_POD_INT8    2
#define ABC_POD_UINT32  5
#define ABC_POD_INT32   6
#define ABC_POD_FLOAT32 10
#define ABC_POD_FLOAT64 11

// Alembic PropertyType enum values
#define ABC_PTYPE_COMPOUND 0
#define ABC_PTYPE_SCALAR   1
#define ABC_PTYPE_ARRAY    2

// Indexed metadata table indices (1-based; 0 is empty metadata "")
#define ABC_MD_NONE          0
#define ABC_MD_BOX           1
#define ABC_MD_POINTS        2
#define ABC_MD_UV_VTX        3
#define ABC_MD_NORMAL_VTX    4
#define ABC_MD_POLYMESH_PROP 5
#define ABC_MD_POLYMESH_OBJ  6
#define ABC_MD_XFORM_PROP    7
#define ABC_MD_XFORM_OBJ     8

static const char *abc_indexed_meta[] = {
    "interpretation=box",
    "geoScope=vtx;interpretation=point",
    "arrayExtent=1;geoScope=vtx;interpretation=vector;isGeomParam=true;podExtent=2;podName=float32_t",
    "arrayExtent=1;geoScope=vtx;interpretation=normal;isGeomParam=true;podExtent=3;podName=float32_t",
    "schema=AbcGeom_PolyMesh_v1;schemaBaseType=AbcGeom_GeomBase_v1",
    "schema=AbcGeom_PolyMesh_v1;schemaBaseType=AbcGeom_GeomBase_v1;schemaObjTitle=AbcGeom_PolyMesh_v1:.geom",
    "schema=AbcGeom_Xform_v3",
    "schema=AbcGeom_Xform_v3;schemaObjTitle=AbcGeom_Xform_v3:.xform",
};

// MurmurHash3 x64 128-bit for sample digests and data block deduplication
static inline u64 abc_rotl64(u64 x, i32 r) {
	return (x << r) | (x >> (64 - r));
}

static inline u64 abc_fmix64(u64 k) {
	k ^= k >> 33;
	k *= 0xff51afd7ed558ccdull;
	k ^= k >> 33;
	k *= 0xc4ceb9fe1a85ec53ull;
	k ^= k >> 33;
	return k;
}

static void abc_hash128(const void *key, size_t len, u64 *out0, u64 *out1) {
	const u8 *data    = (const u8 *)key;
	size_t    nblocks = len / 16;
	u64       h1      = 0x9e3779b97f4a7c15ull;
	u64       h2      = 0xc2b2ae3d27d4eb4full;
	const u64 c1      = 0x87c37b91114253d5ull;
	const u64 c2      = 0x4cf5ad432745937full;

	for (size_t i = 0; i < nblocks; ++i) {
		u64 k1, k2;
		memcpy(&k1, data + i * 16, 8);
		memcpy(&k2, data + i * 16 + 8, 8);
		k1 *= c1;
		k1 = abc_rotl64(k1, 31);
		k1 *= c2;
		h1 ^= k1;
		h1 = abc_rotl64(h1, 27);
		h1 += h2;
		h1 = h1 * 5 + 0x52dce729u;

		k2 *= c2;
		k2 = abc_rotl64(k2, 33);
		k2 *= c1;
		h2 ^= k2;
		h2 = abc_rotl64(h2, 31);
		h2 += h1;
		h2 = h2 * 5 + 0x38495ab5u;
	}

	const u8 *tail = data + nblocks * 16;
	u64       k1   = 0;
	u64       k2   = 0;
	switch (len & 15) {
	case 15:
		k2 ^= (u64)tail[14] << 48;
	case 14:
		k2 ^= (u64)tail[13] << 40;
	case 13:
		k2 ^= (u64)tail[12] << 32;
	case 12:
		k2 ^= (u64)tail[11] << 24;
	case 11:
		k2 ^= (u64)tail[10] << 16;
	case 10:
		k2 ^= (u64)tail[9] << 8;
	case 9:
		k2 ^= (u64)tail[8];
		k2 *= c2;
		k2 = abc_rotl64(k2, 33);
		k2 *= c1;
		h2 ^= k2;
	case 8:
		k1 ^= (u64)tail[7] << 56;
	case 7:
		k1 ^= (u64)tail[6] << 48;
	case 6:
		k1 ^= (u64)tail[5] << 40;
	case 5:
		k1 ^= (u64)tail[4] << 32;
	case 4:
		k1 ^= (u64)tail[3] << 24;
	case 3:
		k1 ^= (u64)tail[2] << 16;
	case 2:
		k1 ^= (u64)tail[1] << 8;
	case 1:
		k1 ^= (u64)tail[0];
		k1 *= c1;
		k1 = abc_rotl64(k1, 31);
		k1 *= c2;
		h1 ^= k1;
	}

	h1 ^= (u64)len;
	h2 ^= (u64)len;
	h1 += h2;
	h2 += h1;
	h1 = abc_fmix64(h1);
	h2 = abc_fmix64(h2);
	h1 += h2;
	h2 += h1;
	*out0 = h1;
	*out1 = h2;
}

typedef struct {
	u8    *data;
	size_t len;
	size_t cap;
} abc_buf_t;

static void abc_buf_reserve(abc_buf_t *b, size_t extra) {
	if (b->len + extra <= b->cap) {
		return;
	}
	size_t cap = b->cap < 256 ? 256 : b->cap * 2;
	while (cap < b->len + extra) {
		cap *= 2;
	}
	b->data = realloc(b->data, cap);
	b->cap  = cap;
}

static void abc_buf_push(abc_buf_t *b, const void *src, size_t n) {
	if (n == 0) {
		return;
	}
	abc_buf_reserve(b, n);
	memcpy(b->data + b->len, src, n);
	b->len += n;
}

static void abc_buf_u8(abc_buf_t *b, u8 v) {
	abc_buf_push(b, &v, 1);
}

static void abc_buf_u32(abc_buf_t *b, u32 v) {
	abc_buf_push(b, &v, 4);
}

static void abc_buf_f64(abc_buf_t *b, f64 v) {
	abc_buf_push(b, &v, 8);
}

static void abc_buf_sized(abc_buf_t *b, u32 v, u32 size_hint) {
	if (size_hint == 0) {
		u8 x = (u8)v;
		abc_buf_push(b, &x, 1);
	}
	else if (size_hint == 1) {
		u16 x = (u16)v;
		abc_buf_push(b, &x, 2);
	}
	else {
		abc_buf_push(b, &v, 4);
	}
}

typedef struct {
	u64 h0;
	u64 h1;
	u64 size;
	u64 off; // 0 means empty slot
} abc_dedup_entry_t;

typedef struct {
	FILE              *fp;
	u64                pos;
	bool               error;
	abc_dedup_entry_t *dedup;
	size_t             dedup_cap;
	size_t             dedup_count;
} abc_writer_t;

static void abc_write_bytes(abc_writer_t *w, const void *ptr, size_t len) {
	if (w->error || len == 0) {
		return;
	}
	if (fwrite(ptr, 1, len, w->fp) != len) {
		w->error = true;
		return;
	}
	w->pos += (u64)len;
}

static void abc_dedup_grow(abc_writer_t *w) {
	size_t             new_cap = w->dedup_cap < 1024 ? 1024 : w->dedup_cap * 2;
	abc_dedup_entry_t *nt      = calloc(new_cap, sizeof(abc_dedup_entry_t));
	size_t             mask    = new_cap - 1;
	for (size_t i = 0; i < w->dedup_cap; ++i) {
		if (w->dedup[i].off != 0) {
			size_t s = (size_t)w->dedup[i].h0 & mask;
			while (nt[s].off != 0) {
				s = (s + 1) & mask;
			}
			nt[s] = w->dedup[i];
		}
	}
	free(w->dedup);
	w->dedup     = nt;
	w->dedup_cap = new_cap;
}

static u64 abc_write_raw_data(abc_writer_t *w, const void *ptr, size_t len) {
	if (len == 0) {
		return ABC_EMPTY_DATA;
	}
	u64 off = w->pos;
	u64 sz  = (u64)len;
	abc_write_bytes(w, &sz, 8);
	abc_write_bytes(w, ptr, len);
	return off | ABC_DATA_BIT;
}

static u64 abc_write_sample_data(abc_writer_t *w, const void *ptr, size_t len) {
	if (len == 0) {
		return ABC_EMPTY_DATA;
	}
	u64 h0, h1;
	abc_hash128(ptr, len, &h0, &h1);

	if (w->dedup_count * 10 >= w->dedup_cap * 7) {
		abc_dedup_grow(w);
	}
	size_t mask = w->dedup_cap - 1;
	size_t s    = (size_t)h0 & mask;
	while (w->dedup[s].off != 0) {
		if (w->dedup[s].h0 == h0 && w->dedup[s].h1 == h1 && w->dedup[s].size == (u64)len) {
			return w->dedup[s].off;
		}
		s = (s + 1) & mask;
	}

	u64 off = w->pos;
	u64 sz  = (u64)(16 + len);
	abc_write_bytes(w, &sz, 8);
	abc_write_bytes(w, &h0, 8);
	abc_write_bytes(w, &h1, 8);
	abc_write_bytes(w, ptr, len);

	u64 tagged       = off | ABC_DATA_BIT;
	w->dedup[s].h0   = h0;
	w->dedup[s].h1   = h1;
	w->dedup[s].size = (u64)len;
	w->dedup[s].off  = tagged;
	w->dedup_count++;
	return tagged;
}

static u64 abc_write_group(abc_writer_t *w, const u64 *children, u64 count) {
	if (count == 0) {
		return ABC_EMPTY_GROUP;
	}
	u64 off = w->pos;
	abc_write_bytes(w, &count, 8);
	abc_write_bytes(w, children, (size_t)count * 8);
	return off;
}

static bool abc_prop_is_const(const u64 *samples, i32 count) {
	for (i32 i = 1; i < count; ++i) {
		if (samples[i] != samples[0]) {
			return false;
		}
	}
	return true;
}

static u32 abc_size_hint(u32 a, u32 b, u32 c) {
	u32 m = a > b ? a : b;
	if (c > m) {
		m = c;
	}
	return m <= 255u ? 0u : (m <= 65535u ? 1u : 2u);
}

static void abc_append_compound_header(abc_buf_t *hdr, const char *name, u32 md_idx) {
	u32 nlen = (u32)strlen(name);
	u32 sh   = abc_size_hint(nlen, 0, 0);
	u32 info = ABC_PTYPE_COMPOUND | (sh << 2) | (md_idx << 20);
	abc_buf_u32(hdr, info);
	abc_buf_sized(hdr, nlen, sh);
	abc_buf_push(hdr, name, nlen);
}

static u64 abc_write_scalar_prop(abc_writer_t *w, abc_buf_t *hdr, const char *name, u32 pod, u32 extent, u32 md_idx, u32 ts_idx, const u64 *samples,
                                 i32 count) {
	bool is_const = abc_prop_is_const(samples, count);
	u64  grp      = abc_write_group(w, samples, is_const ? 1u : (u64)count);

	u32 nlen   = (u32)strlen(name);
	u32 has_ts = ts_idx != 0 ? 1u : 0u;
	u32 sh     = abc_size_hint((u32)count, ts_idx, nlen);
	u32 info   = ABC_PTYPE_SCALAR | (sh << 2) | (pod << 4) | (has_ts << 8) | (1u << 10) | ((is_const ? 1u : 0u) << 11) | (extent << 12) | (md_idx << 20);
	abc_buf_u32(hdr, info);
	abc_buf_sized(hdr, (u32)count, sh);
	if (has_ts) {
		abc_buf_sized(hdr, ts_idx, sh);
	}
	abc_buf_sized(hdr, nlen, sh);
	abc_buf_push(hdr, name, nlen);
	return grp;
}

static u64 abc_write_const_scalar_prop(abc_writer_t *w, abc_buf_t *hdr, const char *name, u32 pod, u32 extent, u32 md_idx, u32 ts_idx, u64 sample, i32 count) {
	u64 grp    = abc_write_group(w, &sample, 1u);
	u32 nlen   = (u32)strlen(name);
	u32 has_ts = ts_idx != 0 ? 1u : 0u;
	u32 sh     = abc_size_hint((u32)count, ts_idx, nlen);
	u32 info   = ABC_PTYPE_SCALAR | (sh << 2) | (pod << 4) | (has_ts << 8) | (1u << 10) | (1u << 11) | (extent << 12) | (md_idx << 20);
	abc_buf_u32(hdr, info);
	abc_buf_sized(hdr, (u32)count, sh);
	if (has_ts) {
		abc_buf_sized(hdr, ts_idx, sh);
	}
	abc_buf_sized(hdr, nlen, sh);
	abc_buf_push(hdr, name, nlen);
	return grp;
}

static u64 abc_write_array_prop(abc_writer_t *w, abc_buf_t *hdr, const char *name, u32 pod, u32 extent, u32 md_idx, u32 ts_idx, const u64 *samples, i32 count,
                                bool homog) {
	bool is_const = abc_prop_is_const(samples, count);
	i32  stored   = is_const ? 1 : count;
	u64 *children = malloc((size_t)stored * 2 * sizeof(u64));
	for (i32 i = 0; i < stored; ++i) {
		children[i * 2]     = samples[i];
		children[i * 2 + 1] = ABC_EMPTY_DATA; // 1D array, size inferred from data blob
	}
	u64 grp = abc_write_group(w, children, (u64)stored * 2);
	free(children);

	u32 nlen   = (u32)strlen(name);
	u32 has_ts = ts_idx != 0 ? 1u : 0u;
	u32 sh     = abc_size_hint((u32)count, ts_idx, nlen);
	u32 hbit   = (is_const || homog) ? 1u : 0u;
	u32 info   = ABC_PTYPE_ARRAY | (sh << 2) | (pod << 4) | (has_ts << 8) | (hbit << 10) | ((is_const ? 1u : 0u) << 11) | (extent << 12) | (md_idx << 20);
	abc_buf_u32(hdr, info);
	abc_buf_sized(hdr, (u32)count, sh);
	if (has_ts) {
		abc_buf_sized(hdr, ts_idx, sh);
	}
	abc_buf_sized(hdr, nlen, sh);
	abc_buf_push(hdr, name, nlen);
	return grp;
}

// Writes an AbcGeom_Xform_v3 compound property + optional visibility property for an Xform object
static u64 abc_write_xform_props(abc_writer_t *w, u64 true_off, u64 op_mat_off, const u64 *xform_samples, i32 num_frames, bool has_non_identity, u32 anim_mask,
                                 const u64 *vis_samples, bool write_vis, u64 out_hash[2]) {
	abc_buf_t xf_hdr = {0};
	u64       xf_children[6];
	u64       xf_count = 0;

	bool xf_const = (xform_samples == NULL) || abc_prop_is_const(xform_samples, num_frames);
	u32  ts_idx   = (xform_samples != NULL) ? 1u : 0u;
	i32  s_count  = (xform_samples != NULL) ? num_frames : 1;

	xf_children[xf_count++] = abc_write_const_scalar_prop(w, &xf_hdr, ".inherits", ABC_POD_BOOL, 1, ABC_MD_NONE, ts_idx, true_off, s_count);
	if (xform_samples != NULL && (has_non_identity || !xf_const)) {
		xf_children[xf_count++] = abc_write_const_scalar_prop(w, &xf_hdr, ".ops", ABC_POD_UINT8, 1, ABC_MD_NONE, 0, op_mat_off, num_frames);
		xf_children[xf_count++] = abc_write_scalar_prop(w, &xf_hdr, ".vals", ABC_POD_FLOAT64, 16, ABC_MD_NONE, 1, xform_samples, num_frames);
		xf_children[xf_count++] = abc_write_const_scalar_prop(w, &xf_hdr, "isNotConstantIdentity", ABC_POD_BOOL, 1, ABC_MD_NONE, 0, true_off, 1);
		if (!xf_const && anim_mask != 0) {
			u32 chans[16];
			i32 nc = 0;
			for (u32 c = 0; c < 16; ++c) {
				if (anim_mask & (1u << c)) {
					chans[nc++] = c;
				}
			}
			u64 ch_off              = abc_write_sample_data(w, chans, (size_t)nc * sizeof(u32));
			xf_children[xf_count++] = abc_write_array_prop(w, &xf_hdr, ".animChans", ABC_POD_UINT32, 1, ABC_MD_NONE, 1, &ch_off, 1, true);
		}
	}
	xf_children[xf_count++] = abc_write_raw_data(w, xf_hdr.data, xf_hdr.len);
	u64 xf_grp              = abc_write_group(w, xf_children, xf_count);
	free(xf_hdr.data);

	abc_buf_t obj_props_hdr = {0};
	u64       obj_props_children[3];
	u64       obj_props_count = 0;
	abc_append_compound_header(&obj_props_hdr, ".xform", ABC_MD_XFORM_PROP);
	obj_props_children[obj_props_count++] = xf_grp;
	if (write_vis && vis_samples != NULL) {
		obj_props_children[obj_props_count++] = abc_write_scalar_prop(w, &obj_props_hdr, "visible", ABC_POD_INT8, 1, ABC_MD_NONE, 1, vis_samples, num_frames);
	}
	obj_props_children[obj_props_count++] = abc_write_raw_data(w, obj_props_hdr.data, obj_props_hdr.len);
	u64 props_grp                         = abc_write_group(w, obj_props_children, obj_props_count);
	abc_hash128(obj_props_children, (size_t)obj_props_count * sizeof(u64), &out_hash[0], &out_hash[1]);
	free(obj_props_hdr.data);
	return props_grp;
}

typedef struct {
	i32  piece_idx;
	u64  shape_grp;
	u64  shape_hashes[4];
	u64 *xform;
	u64 *vis;
	bool has_non_identity;
	bool any_hidden;
	f64  first_mat[16];
	u32  anim_mask;
} abc_chunk_track_t;

typedef struct {
	mesh_object_t        *obj;
	char                 *name;
	bool                  is_fracture;
	i32                   fracture_node_id;
	struct mesh_fracture *fr;
	abc_chunk_track_t    *chunks;
	i32                   chunk_count;
	// Standard single-mesh fields (when !is_fracture)
	u64 *xform;
	u64 *bnds;
	u64 *pos;
	u64 *ind;
	u64 *cnt;
	u64 *uv;
	u64 *nor;
	bool has_non_identity;
	f64  first_mat[16];
	u32  anim_mask;
} abc_obj_track_t;

// Convert Armory Z-up world matrix (column-major) to Alembic Y-up M44d (row-vector convention).
// R(x, y, z) = (x, z, -y), so M_yup = R * M_zup * R^-1.
static void abc_mat4_to_yup(mat4_t m, f64 out[16]) {
	out[0]  = (f64)m.m[0];
	out[1]  = (f64)m.m[2];
	out[2]  = -(f64)m.m[1];
	out[3]  = 0.0;
	out[4]  = (f64)m.m[8];
	out[5]  = (f64)m.m[10];
	out[6]  = -(f64)m.m[9];
	out[7]  = 0.0;
	out[8]  = -(f64)m.m[4];
	out[9]  = -(f64)m.m[6];
	out[10] = (f64)m.m[5];
	out[11] = 0.0;
	out[12] = (f64)m.m[12];
	out[13] = (f64)m.m[14];
	out[14] = -(f64)m.m[13];
	out[15] = 1.0;
}

static bool abc_mat_is_identity(const f64 m[16]) {
	static const f64 id[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
	for (i32 i = 0; i < 16; ++i) {
		if (fabs(m[i] - id[i]) > 1e-7) {
			return false;
		}
	}
	return true;
}

// Writes a static 1-sample PolyMesh shape object from Armory Z-up f32 arrays (used for fracture chunks)
static u64 abc_write_static_polymesh_f32(abc_writer_t *w, const f32 *src_pos, const f32 *src_nor, const f32 *src_tex, const u32 *src_ind, i32 vc, i32 ic,
                                         f32 **pos_s, f32 **nor_s, f32 **uv_s, i32 **ind_s, i32 **cnt_s, size_t *v_cap, size_t *i_cap, u64 out_hashes[4]) {
	i32 fc = ic / 3;
	if ((size_t)vc > *v_cap) {
		*v_cap = (size_t)vc;
		*pos_s = realloc(*pos_s, *v_cap * 3 * sizeof(f32));
		*nor_s = realloc(*nor_s, *v_cap * 3 * sizeof(f32));
		*uv_s  = realloc(*uv_s, *v_cap * 2 * sizeof(f32));
	}
	if ((size_t)ic > *i_cap) {
		*i_cap = (size_t)ic;
		*ind_s = realloc(*ind_s, *i_cap * sizeof(i32));
		*cnt_s = realloc(*cnt_s, (*i_cap / 3) * sizeof(i32));
	}

	f32 *pbuf    = *pos_s;
	f32 *nbuf    = *nor_s;
	f32 *ubuf    = *uv_s;
	i32 *ibuf    = *ind_s;
	i32 *cbuf    = *cnt_s;
	f64  bnds[6] = {1e30, 1e30, 1e30, -1e30, -1e30, -1e30};

	for (i32 v = 0; v < vc; ++v) {
		f32 x           = src_pos[v * 3];
		f32 y           = src_pos[v * 3 + 2];
		f32 z           = -src_pos[v * 3 + 1];
		pbuf[v * 3]     = x;
		pbuf[v * 3 + 1] = y;
		pbuf[v * 3 + 2] = z;
		if ((f64)x < bnds[0])
			bnds[0] = (f64)x;
		if ((f64)y < bnds[1])
			bnds[1] = (f64)y;
		if ((f64)z < bnds[2])
			bnds[2] = (f64)z;
		if ((f64)x > bnds[3])
			bnds[3] = (f64)x;
		if ((f64)y > bnds[4])
			bnds[4] = (f64)y;
		if ((f64)z > bnds[5])
			bnds[5] = (f64)z;

		nbuf[v * 3]     = src_nor[v * 3];
		nbuf[v * 3 + 1] = src_nor[v * 3 + 2];
		nbuf[v * 3 + 2] = -src_nor[v * 3 + 1];

		ubuf[v * 2]     = src_tex[v * 2];
		ubuf[v * 2 + 1] = 1.0f - src_tex[v * 2 + 1];
	}
	for (i32 t = 0; t < fc; ++t) {
		ibuf[t * 3]     = (i32)src_ind[t * 3];
		ibuf[t * 3 + 1] = (i32)src_ind[t * 3 + 2];
		ibuf[t * 3 + 2] = (i32)src_ind[t * 3 + 1];
		cbuf[t]         = 3;
	}

	u64 bnds_off = abc_write_sample_data(w, bnds, sizeof(bnds));
	u64 pos_off  = abc_write_sample_data(w, pbuf, (size_t)vc * 3 * sizeof(f32));
	u64 ind_off  = abc_write_sample_data(w, ibuf, (size_t)ic * sizeof(i32));
	u64 cnt_off  = abc_write_sample_data(w, cbuf, (size_t)fc * sizeof(i32));
	u64 uv_off   = abc_write_sample_data(w, ubuf, (size_t)vc * 2 * sizeof(f32));
	u64 nor_off  = abc_write_sample_data(w, nbuf, (size_t)vc * 3 * sizeof(f32));

	abc_buf_t geom_hdr = {0};
	u64       geom_children[7];
	geom_children[0] = abc_write_const_scalar_prop(w, &geom_hdr, ".selfBnds", ABC_POD_FLOAT64, 6, ABC_MD_BOX, 0, bnds_off, 1);
	geom_children[1] = abc_write_array_prop(w, &geom_hdr, "P", ABC_POD_FLOAT32, 3, ABC_MD_POINTS, 0, &pos_off, 1, true);
	geom_children[2] = abc_write_array_prop(w, &geom_hdr, ".faceIndices", ABC_POD_INT32, 1, ABC_MD_NONE, 0, &ind_off, 1, true);
	geom_children[3] = abc_write_array_prop(w, &geom_hdr, ".faceCounts", ABC_POD_INT32, 1, ABC_MD_NONE, 0, &cnt_off, 1, true);
	geom_children[4] = abc_write_array_prop(w, &geom_hdr, "uv", ABC_POD_FLOAT32, 2, ABC_MD_UV_VTX, 0, &uv_off, 1, true);
	geom_children[5] = abc_write_array_prop(w, &geom_hdr, "N", ABC_POD_FLOAT32, 3, ABC_MD_NORMAL_VTX, 0, &nor_off, 1, true);
	geom_children[6] = abc_write_raw_data(w, geom_hdr.data, geom_hdr.len);
	u64 geom_grp     = abc_write_group(w, geom_children, 7);

	abc_buf_t shape_props_hdr = {0};
	abc_append_compound_header(&shape_props_hdr, ".geom", ABC_MD_POLYMESH_PROP);
	u64 shape_props_children[2] = {geom_grp, abc_write_raw_data(w, shape_props_hdr.data, shape_props_hdr.len)};
	u64 shape_props_grp         = abc_write_group(w, shape_props_children, 2);

	out_hashes[0] = out_hashes[1] = out_hashes[2] = out_hashes[3] = 0;
	abc_hash128(geom_children, sizeof(geom_children), &out_hashes[0], &out_hashes[1]);
	u64 shape_children[2] = {shape_props_grp, abc_write_raw_data(w, out_hashes, 32)};
	u64 shape_obj_grp     = abc_write_group(w, shape_children, 2);

	free(geom_hdr.data);
	free(shape_props_hdr.data);
	return shape_obj_grp;
}

static char *abc_unique_name(const char *raw, abc_obj_track_t *tracks, i32 existing) {
	char base[256];
	i32  n = 0;
	if (raw != NULL) {
		for (i32 i = 0; raw[i] != '\0' && n < 240; ++i) {
			char c    = raw[i];
			base[n++] = (c == '/' || c == '\\' || c == ';') ? '_' : c;
		}
	}
	if (n == 0) {
		memcpy(base, "Mesh", 4);
		n = 4;
	}
	base[n] = '\0';

	char cand[256];
	snprintf(cand, sizeof(cand), "%s", base);
	for (i32 suffix = 1;; ++suffix) {
		bool dup = false;
		for (i32 j = 0; j < existing; ++j) {
			if (strcmp(tracks[j].name, cand) == 0) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			size_t len = strlen(cand) + 1;
			char  *res = malloc(len);
			memcpy(res, cand, len);
			return res;
		}
		snprintf(cand, sizeof(cand), "%s_%d", base, suffix);
	}
}

void export_abc_run(char *path, mesh_object_t_array_t *paint_objects) {
	bool export_all = (paint_objects == NULL || paint_objects == g_project->_->paint_objects);
	if (paint_objects == NULL) {
		paint_objects = g_project->_->paint_objects;
	}
	if (paint_objects == NULL || paint_objects->length == 0) {
		return;
	}

	if (!ends_with(path, ".abc")) {
		path = string_tmp("%s.abc", path);
	}

#ifdef IRON_WINDOWS
	wchar_t wpath[1024];
	MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024);
	FILE *fp = _wfopen(wpath, L"wb");
#else
	FILE *fp = fopen(path, "wb");
#endif
	if (fp == NULL) {
		console_error(tr("Could not open file for writing"));
		return;
	}

	// Collect exported objects (skip hidden/domain helper objects when exporting whole scene)
	i32              obj_count = 0;
	abc_obj_track_t *tracks    = calloc((size_t)paint_objects->length, sizeof(abc_obj_track_t));
	for (i32 i = 0; i < paint_objects->length; ++i) {
		mesh_object_t *p = paint_objects->buffer[i];
		if (p == NULL || p->data == NULL) {
			continue;
		}
		if (export_all && (!p->base->visible || ops_physics_get_shape(p->base) == PHYSICS_SHAPE_DOMAIN)) {
			continue;
		}
		tracks[obj_count].obj  = p;
		tracks[obj_count].name = abc_unique_name(p->base->name, tracks, obj_count);
		obj_count++;
	}
	if (obj_count == 0) {
		for (i32 i = 0; i < paint_objects->length; ++i) {
			mesh_object_t *p = paint_objects->buffer[i];
			if (p == NULL || p->data == NULL) {
				continue;
			}
			tracks[obj_count].obj  = p;
			tracks[obj_count].name = abc_unique_name(p->base->name, tracks, obj_count);
			obj_count++;
		}
	}
	if (obj_count == 0) {
		free(tracks);
		fclose(fp);
		return;
	}

	i32 num_frames = tab_timeline_get_max_frames();
	if (num_frames < 1) {
		num_frames = 1;
	}
	i32 fps = tab_timeline_get_frame_rate();
	if (fps < 1) {
		fps = 24;
	}

	abc_writer_t w = {0};
	w.fp           = fp;

	// Write 16-byte Ogawa file header (unfrozen until finalized)
	u8 header[16] = {'O', 'g', 'a', 'w', 'a', 0x00, 0x00, 0x01, 0, 0, 0, 0, 0, 0, 0, 0};
	abc_write_bytes(&w, header, 16);

	i8  vis_hidden   = 0;  // kVisibilityHidden
	i8  vis_deferred = -1; // kVisibilityDeferred (visible)
	u64 hidden_off   = abc_write_sample_data(&w, &vis_hidden, 1);
	u64 deferred_off = abc_write_sample_data(&w, &vis_deferred, 1);

	// Reusable scratch buffers for frame geometry unpacking
	f32   *pos_scratch = NULL;
	f32   *nor_scratch = NULL;
	f32   *uv_scratch  = NULL;
	i32   *ind_scratch = NULL;
	i32   *cnt_scratch = NULL;
	size_t v_cap       = 0;
	size_t i_cap       = 0;

	i32  saved_frame     = tab_timeline_selected_frame;
	bool was_playing     = tab_timeline_playing;
	tab_timeline_playing = false;

	// Evaluate frame 0 first so simulations initialize and fracture chunk meshes are ready
	tab_timeline_eval_frame(0, true);

	for (i32 oi = 0; oi < obj_count && !w.error; ++oi) {
		abc_obj_track_t *tr    = &tracks[oi];
		mesh_object_t   *p     = tr->obj;
		ui_node_t       *fnode = nodes_mesh_output_fracture_node(p);
		if (fnode != NULL) {
			f32                  *frm = NULL;
			struct mesh_fracture *fr  = sim_world_fracture(p->base->uid, fnode->id, &frm);
			i32                   np  = mesh_fracture_chunk_count(fr);
			if (fr != NULL && frm != NULL && np > 0) {
				if (mesh_fracture_is_solid(fr)) {
					tr->chunks = calloc((size_t)np, sizeof(abc_chunk_track_t));
					i32 cc     = 0;
					for (i32 c = 0; c < np && !w.error; ++c) {
						const f32 *cp, *cn, *ct;
						const u32 *ci;
						i32        vc, ic;
						if (!mesh_fracture_chunk_mesh(fr, c, &cp, &cn, &ct, &ci, &vc, &ic)) {
							continue;
						}
						abc_chunk_track_t *ch = &tr->chunks[cc++];
						ch->piece_idx         = c;
						ch->shape_grp         = abc_write_static_polymesh_f32(&w, cp, cn, ct, ci, vc, ic, &pos_scratch, &nor_scratch, &uv_scratch, &ind_scratch,
						                                                      &cnt_scratch, &v_cap, &i_cap, ch->shape_hashes);
						ch->xform             = malloc((size_t)num_frames * sizeof(u64));
						ch->vis               = malloc((size_t)num_frames * sizeof(u64));
					}
					if (cc > 0) {
						tr->is_fracture      = true;
						tr->fracture_node_id = fnode->id;
						tr->fr               = fr;
						tr->chunk_count      = cc;
					}
					else {
						free(tr->chunks);
						tr->chunks = NULL;
					}
				}
				else {
					f32 *sp, *sn, *st;
					u32 *si;
					i32 *svs, *sis;
					if (mesh_fracture_shell_build(fr, p, fnode, &sp, &sn, &st, &si, &svs, &sis)) {
						tr->chunks = calloc((size_t)np, sizeof(abc_chunk_track_t));
						i32 cc     = 0;
						for (i32 c = 0; c < np && !w.error; ++c) {
							i32 vc = svs[c + 1] - svs[c];
							i32 ic = sis[c + 1] - sis[c];
							if (vc <= 0 || ic < 3) {
								continue;
							}
							abc_chunk_track_t *ch = &tr->chunks[cc++];
							ch->piece_idx         = c;
							ch->shape_grp =
							    abc_write_static_polymesh_f32(&w, sp + svs[c] * 3, sn + svs[c] * 3, st + svs[c] * 2, si + sis[c], vc, ic, &pos_scratch,
								                              &nor_scratch, &uv_scratch, &ind_scratch, &cnt_scratch, &v_cap, &i_cap, ch->shape_hashes);
							ch->xform = malloc((size_t)num_frames * sizeof(u64));
							ch->vis   = malloc((size_t)num_frames * sizeof(u64));
						}
						free(sp);
						free(sn);
						free(st);
						free(si);
						free(svs);
						free(sis);
						if (cc > 0) {
							tr->is_fracture      = true;
							tr->fracture_node_id = fnode->id;
							tr->fr               = fr;
							tr->chunk_count      = cc;
						}
						else {
							free(tr->chunks);
							tr->chunks = NULL;
						}
					}
				}
			}
		}

		if (!tr->is_fracture) {
			tr->xform = malloc((size_t)num_frames * sizeof(u64));
			tr->bnds  = malloc((size_t)num_frames * sizeof(u64));
			tr->pos   = malloc((size_t)num_frames * sizeof(u64));
			tr->ind   = malloc((size_t)num_frames * sizeof(u64));
			tr->cnt   = malloc((size_t)num_frames * sizeof(u64));
			tr->uv    = malloc((size_t)num_frames * sizeof(u64));
			tr->nor   = malloc((size_t)num_frames * sizeof(u64));
		}
	}

	// Stream each timeline frame directly to disk
	for (i32 f = 0; f < num_frames && !w.error; ++f) {
		if (f > 0) {
			tab_timeline_eval_frame(f, true);
		}

		for (i32 oi = 0; oi < obj_count && !w.error; ++oi) {
			abc_obj_track_t *tr = &tracks[oi];
			mesh_object_t   *p  = tr->obj;

			if (tr->is_fracture) {
				f32                  *frm          = NULL;
				struct mesh_fracture *fr           = sim_world_fracture(p->base->uid, tr->fracture_node_id, &frm);
				bool                  any_released = mesh_fracture_any_released(fr, frm);
				for (i32 ci = 0; ci < tr->chunk_count && !w.error; ++ci) {
					abc_chunk_track_t *ch = &tr->chunks[ci];
					mat4_t             cm;
					bool               hidden = false;
					if (fr != NULL && frm != NULL) {
						mesh_fracture_chunk_world_mat(fr, frm, ch->piece_idx, f, any_released, &cm, &hidden);
					}
					else {
						cm = (mat4_t){.m = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}};
					}
					f64 mat[16];
					abc_mat4_to_yup(cm, mat);
					if (f == 0) {
						memcpy(ch->first_mat, mat, sizeof(mat));
					}
					else {
						for (i32 k = 0; k < 16; ++k) {
							if (fabs(mat[k] - ch->first_mat[k]) > 1e-7) {
								ch->anim_mask |= (1u << k);
							}
						}
					}
					if (!abc_mat_is_identity(mat)) {
						ch->has_non_identity = true;
					}
					if (hidden) {
						ch->any_hidden = true;
					}
					ch->xform[f] = abc_write_sample_data(&w, mat, sizeof(mat));
					ch->vis[f]   = hidden ? hidden_off : deferred_off;
				}
				continue;
			}

			transform_update(p->base->transform);

			f64 mat[16];
			abc_mat4_to_yup(p->base->transform->world, mat);
			if (f == 0) {
				memcpy(tr->first_mat, mat, sizeof(mat));
			}
			else {
				for (i32 c = 0; c < 16; ++c) {
					if (fabs(mat[c] - tr->first_mat[c]) > 1e-7) {
						tr->anim_mask |= (1u << c);
					}
				}
			}
			if (!abc_mat_is_identity(mat)) {
				tr->has_non_identity = true;
			}
			tr->xform[f] = abc_write_sample_data(&w, mat, sizeof(mat));

			mesh_data_t *mesh = p->data;
			i16_array_t *posa = (mesh != NULL && mesh->vertex_arrays->length > 0) ? mesh->vertex_arrays->buffer[0]->values : NULL;
			i16_array_t *nora = (mesh != NULL && mesh->vertex_arrays->length > 1) ? mesh->vertex_arrays->buffer[1]->values : NULL;
			i16_array_t *texa = (mesh != NULL && mesh->vertex_arrays->length > 2) ? mesh->vertex_arrays->buffer[2]->values : NULL;
			u32_array_t *inda = mesh != NULL ? mesh->index_array : NULL;

			i32 vc = posa != NULL ? (i32)(posa->length / 4) : 0;
			i32 ic = inda != NULL ? (i32)((inda->length / 3) * 3) : 0;
			i32 fc = ic / 3;

			if (vc <= 0 || fc <= 0) {
				f64 empty_bnds[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
				tr->bnds[f]       = abc_write_sample_data(&w, empty_bnds, sizeof(empty_bnds));
				tr->pos[f]        = ABC_EMPTY_DATA;
				tr->ind[f]        = ABC_EMPTY_DATA;
				tr->cnt[f]        = ABC_EMPTY_DATA;
				tr->uv[f]         = ABC_EMPTY_DATA;
				tr->nor[f]        = ABC_EMPTY_DATA;
				continue;
			}

			if ((size_t)vc > v_cap) {
				v_cap       = (size_t)vc;
				pos_scratch = realloc(pos_scratch, v_cap * 3 * sizeof(f32));
				nor_scratch = realloc(nor_scratch, v_cap * 3 * sizeof(f32));
				uv_scratch  = realloc(uv_scratch, v_cap * 2 * sizeof(f32));
			}
			if ((size_t)ic > i_cap) {
				i_cap       = (size_t)ic;
				ind_scratch = realloc(ind_scratch, i_cap * sizeof(i32));
				cnt_scratch = realloc(cnt_scratch, (i_cap / 3) * sizeof(i32));
			}

			f32 inv     = 1.0f / 32767.0f;
			f32 sc      = mesh->scale_pos * inv;
			f64 bnds[6] = {1e30, 1e30, 1e30, -1e30, -1e30, -1e30};

			for (i32 v = 0; v < vc; ++v) {
				f32 x                  = posa->buffer[v * 4] * sc;
				f32 y                  = posa->buffer[v * 4 + 2] * sc;
				f32 z                  = -posa->buffer[v * 4 + 1] * sc;
				pos_scratch[v * 3]     = x;
				pos_scratch[v * 3 + 1] = y;
				pos_scratch[v * 3 + 2] = z;
				if ((f64)x < bnds[0])
					bnds[0] = (f64)x;
				if ((f64)y < bnds[1])
					bnds[1] = (f64)y;
				if ((f64)z < bnds[2])
					bnds[2] = (f64)z;
				if ((f64)x > bnds[3])
					bnds[3] = (f64)x;
				if ((f64)y > bnds[4])
					bnds[4] = (f64)y;
				if ((f64)z > bnds[5])
					bnds[5] = (f64)z;

				if (nora != NULL && v * 2 + 1 < (i32)nora->length) {
					nor_scratch[v * 3]     = nora->buffer[v * 2] * inv;
					nor_scratch[v * 3 + 1] = posa->buffer[v * 4 + 3] * inv;
					nor_scratch[v * 3 + 2] = -nora->buffer[v * 2 + 1] * inv;
				}
				else {
					nor_scratch[v * 3]     = 0.0f;
					nor_scratch[v * 3 + 1] = 1.0f;
					nor_scratch[v * 3 + 2] = 0.0f;
				}

				if (texa != NULL && v * 2 + 1 < (i32)texa->length) {
					uv_scratch[v * 2]     = texa->buffer[v * 2] * inv;
					uv_scratch[v * 2 + 1] = 1.0f - texa->buffer[v * 2 + 1] * inv;
				}
				else {
					uv_scratch[v * 2]     = 0.0f;
					uv_scratch[v * 2 + 1] = 0.0f;
				}
			}

			// Alembic PolyMesh uses clockwise (CW) face winding; reverse Armory's CCW triangles
			for (i32 t = 0; t < fc; ++t) {
				ind_scratch[t * 3]     = (i32)inda->buffer[t * 3];
				ind_scratch[t * 3 + 1] = (i32)inda->buffer[t * 3 + 2];
				ind_scratch[t * 3 + 2] = (i32)inda->buffer[t * 3 + 1];
				cnt_scratch[t]         = 3;
			}

			tr->bnds[f] = abc_write_sample_data(&w, bnds, sizeof(bnds));
			tr->pos[f]  = abc_write_sample_data(&w, pos_scratch, (size_t)vc * 3 * sizeof(f32));
			tr->ind[f]  = abc_write_sample_data(&w, ind_scratch, (size_t)ic * sizeof(i32));
			tr->cnt[f]  = abc_write_sample_data(&w, cnt_scratch, (size_t)fc * sizeof(i32));
			tr->uv[f]   = abc_write_sample_data(&w, uv_scratch, (size_t)vc * 2 * sizeof(f32));
			tr->nor[f]  = abc_write_sample_data(&w, nor_scratch, (size_t)vc * 3 * sizeof(f32));
		}
	}

	free(pos_scratch);
	free(nor_scratch);
	free(uv_scratch);
	free(ind_scratch);
	free(cnt_scratch);

	// Restore timeline state
	tab_timeline_eval_frame(saved_frame, false);
	if (was_playing) {
		tab_timeline_play();
	}

	// Build Ogawa hierarchy
	u8  bool_true  = 1;
	u8  op_matrix  = 0x30; // kMatrixOperation (3) << 4 | kMatrixHint (0)
	u64 true_off   = abc_write_sample_data(&w, &bool_true, 1);
	u64 op_mat_off = abc_write_sample_data(&w, &op_matrix, 1);

	u64      *top_children = malloc((size_t)(obj_count + 2) * sizeof(u64));
	abc_buf_t top_hdr      = {0};
	top_children[0]        = ABC_EMPTY_GROUP; // Top object has no own properties

	for (i32 oi = 0; oi < obj_count && !w.error; ++oi) {
		abc_obj_track_t *tr = &tracks[oi];

		if (tr->is_fracture) {
			// Parent identity Xform -> Chunk_<i> (animated Xform) -> Chunk_<i>Shape (static PolyMesh)
			u64       parent_hashes[4] = {0, 0, 0, 0};
			u64       parent_props_grp = abc_write_xform_props(&w, true_off, op_mat_off, NULL, 1, false, 0, NULL, false, parent_hashes);
			u64      *parent_children  = malloc((size_t)(tr->chunk_count + 2) * sizeof(u64));
			abc_buf_t parent_hdr       = {0};
			parent_children[0]         = parent_props_grp;

			for (i32 ci = 0; ci < tr->chunk_count && !w.error; ++ci) {
				abc_chunk_track_t *ch           = &tr->chunks[ci];
				u64                ch_hashes[4] = {0, 0, 0, 0};
				u64 ch_props_grp = abc_write_xform_props(&w, true_off, op_mat_off, ch->xform, num_frames, ch->has_non_identity, ch->anim_mask, ch->vis,
				                                         ch->any_hidden, ch_hashes);
				abc_hash128(ch->shape_hashes, sizeof(ch->shape_hashes), &ch_hashes[2], &ch_hashes[3]);

				char cname[64];
				char sname[80];
				snprintf(cname, sizeof(cname), "Chunk_%d", ci);
				snprintf(sname, sizeof(sname), "Chunk_%dShape", ci);
				u32       snlen      = (u32)strlen(sname);
				abc_buf_t ch_obj_hdr = {0};
				abc_buf_u32(&ch_obj_hdr, snlen);
				abc_buf_push(&ch_obj_hdr, sname, snlen);
				abc_buf_u8(&ch_obj_hdr, ABC_MD_POLYMESH_OBJ);
				abc_buf_push(&ch_obj_hdr, ch_hashes, 32);

				u64 ch_obj_children[3]  = {ch_props_grp, ch->shape_grp, abc_write_raw_data(&w, ch_obj_hdr.data, ch_obj_hdr.len)};
				parent_children[1 + ci] = abc_write_group(&w, ch_obj_children, 3);
				free(ch_obj_hdr.data);

				u32 cnlen = (u32)strlen(cname);
				abc_buf_u32(&parent_hdr, cnlen);
				abc_buf_push(&parent_hdr, cname, cnlen);
				abc_buf_u8(&parent_hdr, ABC_MD_XFORM_OBJ);
			}

			abc_hash128(parent_children + 1, (size_t)tr->chunk_count * sizeof(u64), &parent_hashes[2], &parent_hashes[3]);
			abc_buf_push(&parent_hdr, parent_hashes, 32);
			parent_children[1 + tr->chunk_count] = abc_write_raw_data(&w, parent_hdr.data, parent_hdr.len);
			top_children[1 + oi]                 = abc_write_group(&w, parent_children, (u64)(tr->chunk_count + 2));
			free(parent_children);
			free(parent_hdr.data);
		}
		else {
			// Standard single mesh: <Name> (Xform) -> <Name>Shape (PolyMesh)
			abc_buf_t geom_hdr = {0};
			u64       geom_children[7];
			geom_children[0] = abc_write_scalar_prop(&w, &geom_hdr, ".selfBnds", ABC_POD_FLOAT64, 6, ABC_MD_BOX, 1, tr->bnds, num_frames);
			geom_children[1] = abc_write_array_prop(&w, &geom_hdr, "P", ABC_POD_FLOAT32, 3, ABC_MD_POINTS, 1, tr->pos, num_frames, false);
			geom_children[2] = abc_write_array_prop(&w, &geom_hdr, ".faceIndices", ABC_POD_INT32, 1, ABC_MD_NONE, 1, tr->ind, num_frames, false);
			geom_children[3] = abc_write_array_prop(&w, &geom_hdr, ".faceCounts", ABC_POD_INT32, 1, ABC_MD_NONE, 1, tr->cnt, num_frames, false);
			geom_children[4] = abc_write_array_prop(&w, &geom_hdr, "uv", ABC_POD_FLOAT32, 2, ABC_MD_UV_VTX, 1, tr->uv, num_frames, false);
			geom_children[5] = abc_write_array_prop(&w, &geom_hdr, "N", ABC_POD_FLOAT32, 3, ABC_MD_NORMAL_VTX, 1, tr->nor, num_frames, false);
			geom_children[6] = abc_write_raw_data(&w, geom_hdr.data, geom_hdr.len);
			u64 geom_grp     = abc_write_group(&w, geom_children, 7);

			abc_buf_t shape_props_hdr = {0};
			abc_append_compound_header(&shape_props_hdr, ".geom", ABC_MD_POLYMESH_PROP);
			u64 shape_props_children[2] = {geom_grp, abc_write_raw_data(&w, shape_props_hdr.data, shape_props_hdr.len)};
			u64 shape_props_grp         = abc_write_group(&w, shape_props_children, 2);

			u64 shape_hashes[4] = {0, 0, 0, 0};
			abc_hash128(geom_children, sizeof(geom_children), &shape_hashes[0], &shape_hashes[1]);
			u64 shape_children[2] = {shape_props_grp, abc_write_raw_data(&w, shape_hashes, 32)};
			u64 shape_obj_grp     = abc_write_group(&w, shape_children, 2);

			free(geom_hdr.data);
			free(shape_props_hdr.data);

			u64 xf_hashes[4] = {0, 0, 0, 0};
			u64 xf_props_grp =
			    abc_write_xform_props(&w, true_off, op_mat_off, tr->xform, num_frames, tr->has_non_identity, tr->anim_mask, NULL, false, xf_hashes);
			abc_hash128(shape_hashes, sizeof(shape_hashes), &xf_hashes[2], &xf_hashes[3]);

			char shape_name[280];
			snprintf(shape_name, sizeof(shape_name), "%sShape", tr->name);
			u32       snlen      = (u32)strlen(shape_name);
			abc_buf_t xf_obj_hdr = {0};
			abc_buf_u32(&xf_obj_hdr, snlen);
			abc_buf_push(&xf_obj_hdr, shape_name, snlen);
			abc_buf_u8(&xf_obj_hdr, ABC_MD_POLYMESH_OBJ);
			abc_buf_push(&xf_obj_hdr, xf_hashes, 32);

			u64 xf_obj_children[3] = {xf_props_grp, shape_obj_grp, abc_write_raw_data(&w, xf_obj_hdr.data, xf_obj_hdr.len)};
			top_children[1 + oi]   = abc_write_group(&w, xf_obj_children, 3);
			free(xf_obj_hdr.data);
		}

		// Register child object header in Top Object
		u32 nlen = (u32)strlen(tr->name);
		abc_buf_u32(&top_hdr, nlen);
		abc_buf_push(&top_hdr, tr->name, nlen);
		abc_buf_u8(&top_hdr, ABC_MD_XFORM_OBJ);
	}

	// Trailing 32-byte hashes on Top Object child headers
	u64 top_hashes[4] = {0, 0, 0, 0};
	abc_hash128(top_children + 1, (size_t)obj_count * sizeof(u64), &top_hashes[2], &top_hashes[3]);
	abc_buf_push(&top_hdr, top_hashes, 32);
	top_children[1 + obj_count] = abc_write_raw_data(&w, top_hdr.data, top_hdr.len);
	u64 top_grp                 = abc_write_group(&w, top_children, (u64)(obj_count + 2));

	// Root Archive metadata, TimeSamplings, and IndexedMetaData
	i32         archive_ver = 0;
	i32         file_ver    = 10800; // Alembic 1.8.0
	const char *arch_meta   = "_ai_AlembicVersion=Alembic 1.8.0;_ai_Application=Armory";

	abc_buf_t ts_buf = {0};
	// TS[0]: identity sampling
	abc_buf_u32(&ts_buf, 1);
	abc_buf_f64(&ts_buf, 1.0);
	abc_buf_u32(&ts_buf, 1);
	abc_buf_f64(&ts_buf, 0.0);
	// TS[1]: uniform timeline sampling at fps
	abc_buf_u32(&ts_buf, (u32)num_frames);
	abc_buf_f64(&ts_buf, 1.0 / (f64)fps);
	abc_buf_u32(&ts_buf, 1);
	abc_buf_f64(&ts_buf, 0.0);

	abc_buf_t im_buf = {0};
	for (size_t i = 0; i < sizeof(abc_indexed_meta) / sizeof(abc_indexed_meta[0]); ++i) {
		size_t slen = strlen(abc_indexed_meta[i]);
		abc_buf_u8(&im_buf, (u8)slen);
		abc_buf_push(&im_buf, abc_indexed_meta[i], slen);
	}

	u64 root_children[6];
	root_children[0] = abc_write_raw_data(&w, &archive_ver, 4);
	root_children[1] = abc_write_raw_data(&w, &file_ver, 4);
	root_children[2] = top_grp;
	root_children[3] = abc_write_raw_data(&w, arch_meta, strlen(arch_meta));
	root_children[4] = abc_write_raw_data(&w, ts_buf.data, ts_buf.len);
	root_children[5] = abc_write_raw_data(&w, im_buf.data, im_buf.len);
	u64 root_off     = abc_write_group(&w, root_children, 6);

	// Freeze Ogawa header (byte 5 = 0xFF, bytes 8..15 = root_off)
	if (!w.error) {
		u8 frozen = 0xFF;
		if (fseek(fp, 5, SEEK_SET) == 0) {
			fwrite(&frozen, 1, 1, fp);
		}
		if (fseek(fp, 8, SEEK_SET) == 0) {
			fwrite(&root_off, 8, 1, fp);
		}
	}
	fclose(fp);

	free(top_children);
	free(top_hdr.data);
	free(ts_buf.data);
	free(im_buf.data);
	free(w.dedup);
	for (i32 oi = 0; oi < obj_count; ++oi) {
		free(tracks[oi].name);
		if (tracks[oi].is_fracture) {
			for (i32 ci = 0; ci < tracks[oi].chunk_count; ++ci) {
				free(tracks[oi].chunks[ci].xform);
				free(tracks[oi].chunks[ci].vis);
			}
			free(tracks[oi].chunks);
		}
		else {
			free(tracks[oi].xform);
			free(tracks[oi].bnds);
			free(tracks[oi].pos);
			free(tracks[oi].ind);
			free(tracks[oi].cnt);
			free(tracks[oi].uv);
			free(tracks[oi].nor);
		}
	}
	free(tracks);

	if (w.error) {
		console_error(tr("Failed to write Alembic file"));
	}
	else {
		console_info(tr("Alembic exported"));
	}
}
