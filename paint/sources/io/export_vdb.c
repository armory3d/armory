
#include "../global.h"

// OpenVDB (.vdb, format version 224) exporter
// Exports Smoke/Fire simulations as sparse Tree_float_5_4_3 grids (density, flame) across timeline frames
// or voxelizes regular meshes into a density fog volume when no volume objects are present

#define VDB_FILE_VERSION         224u
#define VDB_LIB_MAJOR            10u
#define VDB_LIB_MINOR            0u
#define VDB_COMPRESS_ZIP         0x1u
#define VDB_COMPRESS_ACTIVE_MASK 0x2u
#define VDB_NO_MASK_OR_INACTIVE  0

typedef struct {
	FILE *fp;
	i64   pos;
	bool  error;
} vdb_writer_t;

typedef struct {
	const u8 *atlas;   // mesh_volume_t RGBA atlas (channel 0 = flame, 1 = density), or NULL
	i32       width;   // Atlas width in texels
	i32       tiles;   // Atlas Z-slice columns
	i32       channel; // 0 = flame, 1 = density
	const u8 *dense;   // Dense nx * ny * nz array (non-zero = 1.0f), used when atlas == NULL
	i32       nx;
	i32       ny;
	i32       nz;
} vdb_source_t;

typedef struct {
	u64 mask[8];
	i32 val_offset;
	i32 val_count;
} vdb_leaf_t;

typedef struct {
	u64         child_mask[64];
	vdb_leaf_t *leaves;
	i32         leaf_count;
	i32         leaf_cap;
} vdb_node4_t;

typedef struct {
	i32          origin[3];
	u64          child_mask[512];
	vdb_node4_t *nodes;
	i32          node_count;
	i32          node_cap;
} vdb_node5_t;

typedef struct {
	mesh_object_t *obj;
	char          *name;
	bool           has_fire;
} vdb_vol_track_t;

static FILE *vdb_fopen(const char *path) {
#ifdef IRON_WINDOWS
	wchar_t wpath[1024];
	MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024);
	return _wfopen(wpath, L"wb");
#else
	return fopen(path, "wb");
#endif
}

static bool vdb_seek(vdb_writer_t *w, i64 off) {
	if (w->error) {
		return false;
	}
#ifdef IRON_WINDOWS
	if (_fseeki64(w->fp, off, SEEK_SET) != 0) {
#else
	if (fseeko(w->fp, (off_t)off, SEEK_SET) != 0) {
#endif
		w->error = true;
		return false;
	}
	w->pos = off;
	return true;
}

static void vdb_write(vdb_writer_t *w, const void *ptr, size_t len) {
	if (w->error || len == 0) {
		return;
	}
	if (fwrite(ptr, 1, len, w->fp) != len) {
		w->error = true;
		return;
	}
	w->pos += (i64)len;
}

static void vdb_write_str(vdb_writer_t *w, const char *s) {
	u32 len = (u32)strlen(s);
	vdb_write(w, &len, 4);
	vdb_write(w, s, len);
}

static void vdb_write_meta(vdb_writer_t *w, const char *name, const char *type, const void *val, u32 val_len) {
	vdb_write_str(w, name);
	vdb_write_str(w, type);
	vdb_write(w, &val_len, 4);
	vdb_write(w, val, val_len);
}

static void vdb_write_meta_str(vdb_writer_t *w, const char *name, const char *val) {
	vdb_write_meta(w, name, "string", val, (u32)strlen(val));
}

static void vdb_write_zip(vdb_writer_t *w, const void *data, size_t len) {
	if (len == 0) {
		i64 zero = 0;
		vdb_write(w, &zero, 8);
		return;
	}
	u8  stack_buf[4096];
	int bound = iron_zip_bound((int)len);
	u8 *zbuf  = bound <= (int)sizeof(stack_buf) ? stack_buf : malloc((size_t)bound);
	int zlen  = iron_zip_zdeflate(zbuf, data, (int)len);
	if (zlen > 0 && (size_t)zlen < len) {
		i64 sz = (i64)zlen;
		vdb_write(w, &sz, 8);
		vdb_write(w, zbuf, (size_t)zlen);
	}
	else {
		i64 sz = -(i64)len;
		vdb_write(w, &sz, 8);
		vdb_write(w, data, len);
	}
	if (zbuf != stack_buf) {
		free(zbuf);
	}
}

static inline u8 vdb_sample_u8(const vdb_source_t *src, i32 x, i32 y, i32 z) {
	if (src->atlas != NULL) {
		i32 ox = (z % src->tiles) * src->nx;
		i32 oy = (z / src->tiles) * src->ny;
		return src->atlas[((oy + y) * src->width + ox + x) * 4 + src->channel];
	}
	return src->dense[x + src->nx * (y + src->ny * z)] ? 255 : 0;
}

static void vdb_write_file_header(vdb_writer_t *w, u32 grid_count, i32 frame) {
	static const u8 magic[8]         = {0x20, 0x42, 0x44, 0x56, 0, 0, 0, 0};
	u32             file_version     = VDB_FILE_VERSION;
	u32             lib_major        = VDB_LIB_MAJOR;
	u32             lib_minor        = VDB_LIB_MINOR;
	u8              has_grid_offsets = 1;
	char            uuid[40];
	snprintf(uuid, sizeof(uuid), "41524d4f-5259-4000-8000-%012x", (u32)(frame >= 0 ? frame : 0));
	u32 file_meta_count = 0;

	vdb_write(w, magic, 8);
	vdb_write(w, &file_version, 4);
	vdb_write(w, &lib_major, 4);
	vdb_write(w, &lib_minor, 4);
	vdb_write(w, &has_grid_offsets, 1);
	vdb_write(w, uuid, 36);
	vdb_write(w, &file_meta_count, 4);
	vdb_write(w, &grid_count, 4);
}

static void vdb_write_grid(vdb_writer_t *w, const char *name, const vdb_source_t *src, f64 voxel_size, const f64 origin[3]) {
	if (voxel_size <= 1e-9) {
		voxel_size = 1.0;
	}

	// Build sparse Tree_float_5_4_3 (Root -> Internal5 [32^3] -> Internal4 [16^3] -> Leaf3 [8^3])
	vdb_node5_t *roots      = NULL;
	i32          root_count = 0;
	i32          root_cap   = 0;
	f32         *vals       = NULL;
	i32          val_count  = 0;
	i32          val_cap    = 0;
	i32          bmin[3]    = {2147483647, 2147483647, 2147483647};
	i32          bmax[3]    = {-2147483647 - 1, -2147483647 - 1, -2147483647 - 1};
	i64          vox_count  = 0;

	if (src != NULL && (src->atlas != NULL || src->dense != NULL) && src->nx > 0 && src->ny > 0 && src->nz > 0) {
		i32 nrx = (src->nx + 4095) >> 12;
		i32 nry = (src->ny + 4095) >> 12;
		i32 nrz = (src->nz + 4095) >> 12;

		for (i32 rx = 0; rx < nrx; ++rx) {
			i32 bx0 = rx << 12;
			i32 m1x = (src->nx - 1 - bx0) >> 7;
			if (m1x > 31) {
				m1x = 31;
			}
			for (i32 ry = 0; ry < nry; ++ry) {
				i32 by0 = ry << 12;
				i32 m1y = (src->ny - 1 - by0) >> 7;
				if (m1y > 31) {
					m1y = 31;
				}
				for (i32 rz = 0; rz < nrz; ++rz) {
					i32 bz0 = rz << 12;
					i32 m1z = (src->nz - 1 - bz0) >> 7;
					if (m1z > 31) {
						m1z = 31;
					}

					vdb_node5_t n5 = {0};
					n5.origin[0]   = bx0;
					n5.origin[1]   = by0;
					n5.origin[2]   = bz0;

					for (i32 i1x = 0; i1x <= m1x; ++i1x) {
						i32 bx1 = bx0 + (i1x << 7);
						i32 m2x = (src->nx - 1 - bx1) >> 3;
						if (m2x > 15) {
							m2x = 15;
						}
						for (i32 i1y = 0; i1y <= m1y; ++i1y) {
							i32 by1 = by0 + (i1y << 7);
							i32 m2y = (src->ny - 1 - by1) >> 3;
							if (m2y > 15) {
								m2y = 15;
							}
							for (i32 i1z = 0; i1z <= m1z; ++i1z) {
								i32 bz1 = bz0 + (i1z << 7);
								i32 m2z = (src->nz - 1 - bz1) >> 3;
								if (m2z > 15) {
									m2z = 15;
								}

								vdb_node4_t n4 = {0};

								for (i32 i2x = 0; i2x <= m2x; ++i2x) {
									i32 bx2 = bx1 + (i2x << 3);
									i32 lx1 = src->nx - bx2;
									if (lx1 > 8) {
										lx1 = 8;
									}
									for (i32 i2y = 0; i2y <= m2y; ++i2y) {
										i32 by2 = by1 + (i2y << 3);
										i32 ly1 = src->ny - by2;
										if (ly1 > 8) {
											ly1 = 8;
										}
										for (i32 i2z = 0; i2z <= m2z; ++i2z) {
											i32 bz2 = bz1 + (i2z << 3);
											i32 lz1 = src->nz - bz2;
											if (lz1 > 8) {
												lz1 = 8;
											}

											u64 lmask[8] = {0};
											f32 lvals[512];
											i32 lcnt = 0;

											for (i32 lx = 0; lx < lx1; ++lx) {
												i32 gx = bx2 + lx;
												for (i32 ly = 0; ly < ly1; ++ly) {
													i32 gy = by2 + ly;
													for (i32 lz = 0; lz < lz1; ++lz) {
														i32 gz  = bz2 + lz;
														u8  raw = vdb_sample_u8(src, gx, gy, gz);
														if (raw == 0) {
															continue;
														}
														i32 off = (lx << 6) | (ly << 3) | lz;
														lmask[off >> 6] |= 1ull << (off & 63);
														lvals[lcnt++] = (f32)raw * (1.0f / 255.0f);
														if (gx < bmin[0]) {
															bmin[0] = gx;
														}
														if (gy < bmin[1]) {
															bmin[1] = gy;
														}
														if (gz < bmin[2]) {
															bmin[2] = gz;
														}
														if (gx > bmax[0]) {
															bmax[0] = gx;
														}
														if (gy > bmax[1]) {
															bmax[1] = gy;
														}
														if (gz > bmax[2]) {
															bmax[2] = gz;
														}
													}
												}
											}

											if (lcnt > 0) {
												if (val_count + lcnt > val_cap) {
													val_cap = val_cap < 4096 ? 4096 : val_cap * 2;
													while (val_cap < val_count + lcnt) {
														val_cap *= 2;
													}
													vals = realloc(vals, (size_t)val_cap * sizeof(f32));
												}
												memcpy(vals + val_count, lvals, (size_t)lcnt * sizeof(f32));

												if (n4.leaf_count >= n4.leaf_cap) {
													n4.leaf_cap = n4.leaf_cap < 16 ? 16 : n4.leaf_cap * 2;
													n4.leaves   = realloc(n4.leaves, (size_t)n4.leaf_cap * sizeof(vdb_leaf_t));
												}
												vdb_leaf_t *lf = &n4.leaves[n4.leaf_count++];
												memcpy(lf->mask, lmask, sizeof(lmask));
												lf->val_offset = val_count;
												lf->val_count  = lcnt;
												val_count += lcnt;
												vox_count += lcnt;

												i32 off4 = (i2x << 8) | (i2y << 4) | i2z;
												n4.child_mask[off4 >> 6] |= 1ull << (off4 & 63);
											}
										}
									}
								}

								if (n4.leaf_count > 0) {
									if (n5.node_count >= n5.node_cap) {
										n5.node_cap = n5.node_cap < 8 ? 8 : n5.node_cap * 2;
										n5.nodes    = realloc(n5.nodes, (size_t)n5.node_cap * sizeof(vdb_node4_t));
									}
									n5.nodes[n5.node_count++] = n4;
									i32 off5                  = (i1x << 10) | (i1y << 5) | i1z;
									n5.child_mask[off5 >> 6] |= 1ull << (off5 & 63);
								}
							}
						}
					}

					if (n5.node_count > 0) {
						if (root_count >= root_cap) {
							root_cap = root_cap < 4 ? 4 : root_cap * 2;
							roots    = realloc(roots, (size_t)root_cap * sizeof(vdb_node5_t));
						}
						roots[root_count++] = n5;
					}
				}
			}
		}
	}

	// GridDescriptor header
	vdb_write_str(w, name);
	vdb_write_str(w, "Tree_float_5_4_3");
	vdb_write_str(w, "");
	i64 offsets_pos = w->pos;
	i64 offsets[3]  = {0, 0, 0};
	vdb_write(w, offsets, sizeof(offsets));

	// Grid data starts here
	i64 grid_pos = w->pos;
	u32 comp     = VDB_COMPRESS_ZIP | VDB_COMPRESS_ACTIVE_MASK;
	vdb_write(w, &comp, 4);

	// Grid metadata (alphabetical order)
	u32 meta_count = 7;
	vdb_write(w, &meta_count, 4);
	vdb_write_meta_str(w, "class", "fog volume");
	vdb_write_meta_str(w, "creator", "Armory");
	vdb_write_meta(w, "file_bbox_max", "vec3i", bmax, 12);
	vdb_write_meta(w, "file_bbox_min", "vec3i", bmin, 12);
	vdb_write_meta_str(w, "file_compression", "zip + active values");
	vdb_write_meta(w, "file_voxel_count", "int64", &vox_count, 8);
	vdb_write_meta_str(w, "name", name);

	// Transform: UniformScaleTranslateMap
	f64 inv_s        = 1.0 / voxel_size;
	f64 inv_s2       = inv_s * inv_s;
	f64 inv_2s       = 0.5 * inv_s;
	f64 map_data[18] = {
	    origin[0], origin[1], origin[2], voxel_size, voxel_size, voxel_size, voxel_size, voxel_size, voxel_size,
	    inv_s,     inv_s,     inv_s,     inv_s2,     inv_s2,     inv_s2,     inv_2s,     inv_2s,     inv_2s,
	};
	vdb_write_str(w, "UniformScaleTranslateMap");
	vdb_write(w, map_data, sizeof(map_data));

	// Tree topology
	i32 buf_count  = 1;
	f32 background = 0.0f;
	u32 num_tiles  = 0;
	u32 num_child  = (u32)root_count;
	vdb_write(w, &buf_count, 4);
	vdb_write(w, &background, 4);
	vdb_write(w, &num_tiles, 4);
	vdb_write(w, &num_child, 4);

	static const u64 zero_mask[512] = {0};
	i8               mask_meta      = VDB_NO_MASK_OR_INACTIVE;
	i64              zero_zip       = 0;

	for (i32 ri = 0; ri < root_count && !w->error; ++ri) {
		vdb_node5_t *n5 = &roots[ri];
		vdb_write(w, n5->origin, 12);
		vdb_write(w, n5->child_mask, sizeof(n5->child_mask));
		vdb_write(w, zero_mask, 4096);
		vdb_write(w, &mask_meta, 1);
		vdb_write(w, &zero_zip, 8);

		for (i32 ni = 0; ni < n5->node_count && !w->error; ++ni) {
			vdb_node4_t *n4 = &n5->nodes[ni];
			vdb_write(w, n4->child_mask, sizeof(n4->child_mask));
			vdb_write(w, zero_mask, 512);
			vdb_write(w, &mask_meta, 1);
			vdb_write(w, &zero_zip, 8);

			for (i32 li = 0; li < n4->leaf_count && !w->error; ++li) {
				vdb_write(w, n4->leaves[li].mask, sizeof(n4->leaves[li].mask));
			}
		}
	}

	// Tree buffers (leaf voxel values)
	i64 block_pos = w->pos;
	for (i32 ri = 0; ri < root_count && !w->error; ++ri) {
		vdb_node5_t *n5 = &roots[ri];
		for (i32 ni = 0; ni < n5->node_count && !w->error; ++ni) {
			vdb_node4_t *n4 = &n5->nodes[ni];
			for (i32 li = 0; li < n4->leaf_count && !w->error; ++li) {
				vdb_leaf_t *lf = &n4->leaves[li];
				vdb_write(w, lf->mask, sizeof(lf->mask));
				vdb_write(w, &mask_meta, 1);
				vdb_write_zip(w, vals + lf->val_offset, (size_t)lf->val_count * sizeof(f32));
			}
		}
	}
	i64 end_pos = w->pos;

	// Patch GridDescriptor offsets
	offsets[0] = grid_pos;
	offsets[1] = block_pos;
	offsets[2] = end_pos;
	if (vdb_seek(w, offsets_pos)) {
		vdb_write(w, offsets, sizeof(offsets));
		vdb_seek(w, end_pos);
	}

	// Cleanup
	for (i32 ri = 0; ri < root_count; ++ri) {
		for (i32 ni = 0; ni < roots[ri].node_count; ++ni) {
			free(roots[ri].nodes[ni].leaves);
		}
		free(roots[ri].nodes);
	}
	free(roots);
	free(vals);
}

static char *vdb_unique_name(const char *raw, vdb_vol_track_t *tracks, i32 existing) {
	char base[128];
	i32  n = 0;
	if (raw != NULL) {
		for (const char *s = raw; *s != '\0' && n < 120; ++s) {
			char c    = *s;
			bool ok   = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
			base[n++] = ok ? c : '_';
		}
	}
	if (n == 0) {
		memcpy(base, "Volume", 6);
		n = 6;
	}
	base[n] = '\0';

	char cand[160];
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

static bool vdb_export_meshes_voxelized(const char *file_path, mesh_object_t_array_t *paint_objects, bool export_all) {
	i32             count = 0;
	mesh_object_t **objs  = malloc((size_t)paint_objects->length * sizeof(mesh_object_t *));
	for (i32 i = 0; i < paint_objects->length; ++i) {
		mesh_object_t *p = paint_objects->buffer[i];
		if (p == NULL || p->data == NULL) {
			continue;
		}
		if (export_all && (!p->base->visible || ops_physics_get_shape(p->base) == PHYSICS_SHAPE_DOMAIN)) {
			continue;
		}
		objs[count++] = p;
	}
	if (count == 0) {
		for (i32 i = 0; i < paint_objects->length; ++i) {
			mesh_object_t *p = paint_objects->buffer[i];
			if (p != NULL && p->data != NULL) {
				objs[count++] = p;
			}
		}
	}
	if (count == 0) {
		free(objs);
		return false;
	}

	// Compute world-space bounding box of exported meshes
	f32  mn[3] = {1e30f, 1e30f, 1e30f};
	f32  mx[3] = {-1e30f, -1e30f, -1e30f};
	bool any   = false;
	for (i32 i = 0; i < count; ++i) {
		mesh_object_t *p    = objs[i];
		mesh_data_t   *mesh = p->data;
		i16_array_t   *posa = mesh->vertex_arrays->length > 0 ? mesh->vertex_arrays->buffer[0]->values : NULL;
		if (posa == NULL || posa->length < 4) {
			continue;
		}
		transform_update(p->base->transform);
		mat4_t m   = p->base->transform->world_unpack;
		f32    inv = 1.0f / 32767.0f;
		i32    vc  = (i32)(posa->length / 4);
		for (i32 v = 0; v < vc; ++v) {
			vec4_t w    = vec4_apply_mat4((vec4_t){posa->buffer[v * 4] * inv, posa->buffer[v * 4 + 1] * inv, posa->buffer[v * 4 + 2] * inv, 1.0f}, m);
			f32    q[3] = {w.x, w.y, w.z};
			for (i32 a = 0; a < 3; ++a) {
				if (q[a] < mn[a]) {
					mn[a] = q[a];
				}
				if (q[a] > mx[a]) {
					mx[a] = q[a];
				}
			}
			any = true;
		}
	}

	FILE *fp = vdb_fopen(file_path);
	if (fp == NULL) {
		free(objs);
		return false;
	}
	vdb_writer_t w = {.fp = fp};
	vdb_write_file_header(&w, 1, 0);

	if (!any || (mx[0] <= mn[0] && mx[1] <= mn[1] && mx[2] <= mn[2])) {
		f64 zero_origin[3] = {0.0, 0.0, 0.0};
		vdb_write_grid(&w, "density", NULL, 1.0, zero_origin);
		fclose(fp);
		free(objs);
		return !w.error;
	}

	f32 extent = fmaxf(mx[0] - mn[0], fmaxf(mx[1] - mn[1], mx[2] - mn[2]));
	f32 cell   = fmaxf(extent / 64.0f, 1e-4f);
	i32 nx, ny, nz;
	for (;;) {
		nx = (i32)ceilf((mx[0] - mn[0]) / cell) + 2;
		ny = (i32)ceilf((mx[1] - mn[1]) / cell) + 2;
		nz = (i32)ceilf((mx[2] - mn[2]) / cell) + 2;
		if ((i64)nx * ny * nz <= 524288) {
			break;
		}
		cell *= 1.25f;
	}

	f32 gorigin[3] = {mn[0] - cell * 0.5f, mn[1] - cell * 0.5f, mn[2] - cell * 0.5f};
	u8 *inside     = calloc((size_t)nx * ny * nz, 1);
	u8 *tmp_in     = malloc((size_t)nx * ny * nz);

	for (i32 i = 0; i < count; ++i) {
		mesh_object_t *p    = objs[i];
		mesh_data_t   *mesh = p->data;
		i16_array_t   *posa = mesh->vertex_arrays->length > 0 ? mesh->vertex_arrays->buffer[0]->values : NULL;
		u32_array_t   *inda = mesh->index_array;
		if (posa == NULL || inda == NULL || inda->length < 3) {
			continue;
		}
		i32    vc  = (i32)(posa->length / 4);
		i32    ic  = (i32)((inda->length / 3) * 3);
		f32   *pos = malloc((size_t)vc * 3 * sizeof(f32));
		mat4_t m   = p->base->transform->world_unpack;
		f32    inv = 1.0f / 32767.0f;
		for (i32 v = 0; v < vc; ++v) {
			vec4_t wp      = vec4_apply_mat4((vec4_t){posa->buffer[v * 4] * inv, posa->buffer[v * 4 + 1] * inv, posa->buffer[v * 4 + 2] * inv, 1.0f}, m);
			pos[v * 3]     = wp.x;
			pos[v * 3 + 1] = wp.y;
			pos[v * 3 + 2] = wp.z;
		}
		nodes_mesh_geo_voxelize(pos, inda->buffer, ic, gorigin, cell, nx, ny, nz, tmp_in);
		for (i32 c = 0; c < nx * ny * nz; ++c) {
			inside[c] |= tmp_in[c];
		}
		free(pos);
	}

	vdb_source_t src     = {.dense = inside, .nx = nx, .ny = ny, .nz = nz};
	f64          orig[3] = {(f64)gorigin[0], (f64)gorigin[1], (f64)gorigin[2]};
	vdb_write_grid(&w, "density", &src, (f64)cell, orig);

	fclose(fp);
	free(inside);
	free(tmp_in);
	free(objs);
	return !w.error;
}

void export_vdb_run(char *path, mesh_object_t_array_t *paint_objects) {
	bool export_all = (paint_objects == NULL || paint_objects == g_project->_->paint_objects);
	if (paint_objects == NULL) {
		paint_objects = g_project->_->paint_objects;
	}
	if (paint_objects == NULL || paint_objects->length == 0) {
		return;
	}

	// Copy base path without trailing ".vdb"
	size_t plen = strlen(path);
	if (plen >= 4 && ends_with(path, ".vdb")) {
		plen -= 4;
	}
	char *base_path = malloc(plen + 1);
	memcpy(base_path, path, plen);
	base_path[plen] = '\0';

	// Collect smoke/fire volume objects
	i32              vol_count = 0;
	vdb_vol_track_t *vols      = calloc((size_t)paint_objects->length, sizeof(vdb_vol_track_t));
	for (i32 i = 0; i < paint_objects->length; ++i) {
		mesh_object_t *p = paint_objects->buffer[i];
		if (p == NULL || !nodes_mesh_is_volume(p)) {
			continue;
		}
		if (export_all && (!p->base->visible || ops_physics_get_shape(p->base) == PHYSICS_SHAPE_DOMAIN)) {
			continue;
		}
		vols[vol_count].obj      = p;
		vols[vol_count].name     = vdb_unique_name(p->base->name, vols, vol_count);
		vols[vol_count].has_fire = nodes_mesh_is_fire(p);
		vol_count++;
	}
	if (vol_count == 0) {
		for (i32 i = 0; i < paint_objects->length; ++i) {
			mesh_object_t *p = paint_objects->buffer[i];
			if (p == NULL || !nodes_mesh_is_volume(p)) {
				continue;
			}
			vols[vol_count].obj      = p;
			vols[vol_count].name     = vdb_unique_name(p->base->name, vols, vol_count);
			vols[vol_count].has_fire = nodes_mesh_is_fire(p);
			vol_count++;
		}
	}

	// If no smoke/fire volumes exist, fall back to voxelizing regular meshes into a single VDB
	if (vol_count == 0) {
		free(vols);
		char *single_path = string_tmp("%s.vdb", base_path);
		bool  ok          = vdb_export_meshes_voxelized(single_path, paint_objects, export_all);
		free(base_path);
		if (ok) {
			console_info(tr("VDB exported"));
		}
		else {
			console_error(tr("Failed to write VDB file"));
		}
		return;
	}

	u32 total_grids = 0;
	for (i32 vi = 0; vi < vol_count; ++vi) {
		total_grids += vols[vi].has_fire ? 2u : 1u;
	}

	i32 num_frames = tab_timeline_get_max_frames();
	if (num_frames < 1) {
		num_frames = 1;
	}

	i32  saved_frame     = tab_timeline_selected_frame;
	bool was_playing     = tab_timeline_playing;
	tab_timeline_playing = false;

	bool error = false;
	for (i32 f = 0; f < num_frames && !error; ++f) {
		tab_timeline_eval_frame(f, true);

		char *frame_path = num_frames > 1 ? string_tmp("%s_%04d.vdb", base_path, f) : string_tmp("%s.vdb", base_path);
		FILE *fp         = vdb_fopen(frame_path);
		if (fp == NULL) {
			error = true;
			break;
		}

		vdb_writer_t w = {.fp = fp};
		vdb_write_file_header(&w, total_grids, f);

		for (i32 vi = 0; vi < vol_count && !w.error; ++vi) {
			vdb_vol_track_t *vt = &vols[vi];
			mesh_volume_t   *v  = mesh_volume_get(vt->obj->base->uid);

			char dens_name[192];
			char flame_name[192];
			if (vol_count == 1) {
				snprintf(dens_name, sizeof(dens_name), "density");
				snprintf(flame_name, sizeof(flame_name), "flame");
			}
			else {
				snprintf(dens_name, sizeof(dens_name), "%s_density", vt->name);
				snprintf(flame_name, sizeof(flame_name), "%s_flame", vt->name);
			}

			if (v != NULL && v->atlas != NULL && v->n[0] > 0 && v->n[1] > 0 && v->n[2] > 0 && v->width >= v->n[0]) {
				f64          cell      = (f64)v->cell;
				f64          origin[3] = {(f64)v->min[0] + 0.5 * cell, (f64)v->min[1] + 0.5 * cell, (f64)v->min[2] + 0.5 * cell};
				vdb_source_t src       = {
				    .atlas   = v->atlas,
				    .width   = v->width,
				    .tiles   = v->width / v->n[0],
				    .channel = 1,
				    .nx      = v->n[0],
				    .ny      = v->n[1],
				    .nz      = v->n[2],
				};
				vdb_write_grid(&w, dens_name, &src, cell, origin);
				if (vt->has_fire && !w.error) {
					src.channel = 0;
					vdb_write_grid(&w, flame_name, &src, cell, origin);
				}
			}
			else {
				f64 zero_origin[3] = {0.0, 0.0, 0.0};
				vdb_write_grid(&w, dens_name, NULL, 1.0, zero_origin);
				if (vt->has_fire && !w.error) {
					vdb_write_grid(&w, flame_name, NULL, 1.0, zero_origin);
				}
			}
		}

		fclose(fp);
		if (w.error) {
			error = true;
		}
	}

	tab_timeline_eval_frame(saved_frame, false);
	if (was_playing) {
		tab_timeline_play();
	}

	for (i32 vi = 0; vi < vol_count; ++vi) {
		free(vols[vi].name);
	}
	free(vols);
	free(base_path);

	if (error) {
		console_error(tr("Failed to write VDB file"));
	}
	else {
		console_info(tr("VDB exported"));
	}
}
