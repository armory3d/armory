
cbuffer constant_buffer {
	uint4  op;      // kernel, items, threads_per_row, substep_index
	uint4  counts;  // strand_count, verts_per_strand, body_count, field_count
	uint4  flags;   // substeps, has_scalp_sdf, has_world_sdf, aux_flags (bit0: ocean, bit1: ext, bit2: hgrid)
	uint4  sdims;   // scalp_res, world_res, hgrid_res, pad
	float4 grav;    // gx, gy, gz, sdt
	float4 params;  // stiffness, damping, friction, thickness
	float4 params2; // volume, sim_time, particle_mass, drag
	float4 params3; // adhesion, pad, pad, pad
	float4 scalp0;  // scalp_min.xyz, scalp_inv_cell
	float4 world0;  // world_min.xyz, world_inv_cell
	float4 ocean0;  // ocean_min_x, ocean_min_y, ocean_inv_sx, ocean_inv_sy
	float4 ocean1;  // ocean_base_z, ocean_buoyancy, ocean_phys_res, pad
	float4 hgrid0;  // hgrid_min.xyz, hgrid_inv_cell
	float4 sinv0;   // scalp_inv_world row 0
	float4 sinv1;   // scalp_inv_world row 1
	float4 sinv2;   // scalp_inv_world row 2
};

uint data[];

// Buffer header slot indices (stored at data[0..15])
const int S_POS       = 0;  // total_verts * 3 floats: current world position
const int S_PREV      = 1;  // total_verts * 3 floats: previous substep position
const int S_VEL       = 2;  // total_verts * 3 floats: current world velocity
const int S_REST      = 3;  // total_verts * 3 floats: rest segment vector in root-local frame
const int S_ROOT      = 4;  // strand_count * 16 floats: prev_pos3, seg_len, curr_pos3, frame_dt, prev_quat4, curr_quat4
const int S_BODIES    = 5;  // body_count * 20 floats: pos3, type, half3, inv_mass, quat4, vel3, bacc_idx, angvel3, pad
const int S_BACC      = 6;  // max_bodies * 6 uints: fixed-point impulse3, torque3
const int S_FIELDS    = 7;  // field_count * 8 floats: pos3, is_wind, dir3, strength
const int S_SCALP_SDF = 8;  // scalp_res^3 * 4 floats: dist, nx, ny, nz (scalp local space)
const int S_WORLD_SDF = 9;  // world_res^3 * 4 floats: dist, nx, ny, nz (world space)
const int S_OCEAN     = 10; // ocean_res^2 * 4 floats: Dx, Dy, Dz+eta, vz+veta
const int S_EXT       = 11; // total_verts * 4 floats: fluid/smoke vx, vy, vz, wet
const int S_HGRID     = 12; // hgrid_res^3 * 4 uints: count, fixed-point vx, vy, vz

const int K_STEP        = 0;
const int K_HGRID_CLEAR = 1;
const int K_HGRID_SPLAT = 2;

const float ACC_SCALE = 16384.0;
const float VEL_SCALE = 1024.0;
const float INV_VEL   = 0.0009765625; // 1 / 1024

uint slot(int s) {
	return data[uint(s)];
}

float ld(uint off, int i) {
	return asfloat(data[off + uint(i)]);
}

void st(uint off, int i, float v) {
	data[off + uint(i)] = asuint(v);
}

float3 ld3(uint off, int idx) {
	int o = idx * 3;
	return float3(ld(off, o), ld(off, o + 1), ld(off, o + 2));
}

void st3(uint off, int idx, float3 v) {
	int o = idx * 3;
	st(off, o, v.x);
	st(off, o + 1, v.y);
	st(off, o + 2, v.z);
}

uint to_fixed(float v, float scale) {
	return uint(int(floor(clamp(v * scale, -2000000000.0, 2000000000.0) + 0.5)));
}

float3 qrot(float4 q, float3 v) {
	float3 t = cross(q.xyz, v) * 2.0;
	return v + t * q.w + cross(q.xyz, t);
}

float3 qrot_inv(float4 q, float3 v) {
	return qrot(float4(-q.x, -q.y, -q.z, q.w), v);
}

float4 qmul(float4 a, float4 b) {
	return float4(a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
	              a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
	              a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
	              a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z);
}

float4 qnlerp(float4 a, float4 b, float t) {
	if (dot(a, b) < 0.0) {
		b = -b;
	}
	float4 r = a + (b - a) * t;
	float  l = length(r);
	if (l > 0.000001) {
		return r / l;
	}
	return float4(0.0, 0.0, 0.0, 1.0);
}

// Trilinear SDF sample: issues all 8 distance loads back-to-back, skips 24 normal loads when dist >= max_d
float4 sample_sdf_grid(uint off, int res, float3 gmin, float inv_cell, float3 p, float max_d) {
	float3 f = (p - gmin) * inv_cell - float3(0.5, 0.5, 0.5);
	float  m = float(res - 1);
	if (f.x < 0.0 || f.y < 0.0 || f.z < 0.0 || f.x >= m || f.y >= m || f.z >= m) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	int   ix   = min(int(floor(f.x)), res - 2);
	int   iy   = min(int(floor(f.y)), res - 2);
	int   iz   = min(int(floor(f.z)), res - 2);
	float tx   = f.x - float(ix);
	float ty   = f.y - float(iy);
	float tz   = f.z - float(iz);
	int   sy   = res;
	int   sz   = res * res;
	int   i000 = (ix + sy * (iy + sy * iz)) * 4;
	int   i100 = i000 + 4;
	int   i010 = i000 + sy * 4;
	int   i110 = i010 + 4;
	int   i001 = i000 + sz * 4;
	int   i101 = i001 + 4;
	int   i011 = i001 + sy * 4;
	int   i111 = i011 + 4;

	float d000 = ld(off, i000);
	float d100 = ld(off, i100);
	float d010 = ld(off, i010);
	float d110 = ld(off, i110);
	float d001 = ld(off, i001);
	float d101 = ld(off, i101);
	float d011 = ld(off, i011);
	float d111 = ld(off, i111);
	float dist = lerp(lerp(lerp(d000, d100, tx), lerp(d010, d110, tx), ty),
	                  lerp(lerp(d001, d101, tx), lerp(d011, d111, tx), ty), tz);
	if (dist >= max_d) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}

	float3 n000 = float3(ld(off, i000 + 1), ld(off, i000 + 2), ld(off, i000 + 3));
	float3 n100 = float3(ld(off, i100 + 1), ld(off, i100 + 2), ld(off, i100 + 3));
	float3 n010 = float3(ld(off, i010 + 1), ld(off, i010 + 2), ld(off, i010 + 3));
	float3 n110 = float3(ld(off, i110 + 1), ld(off, i110 + 2), ld(off, i110 + 3));
	float3 n001 = float3(ld(off, i001 + 1), ld(off, i001 + 2), ld(off, i001 + 3));
	float3 n101 = float3(ld(off, i101 + 1), ld(off, i101 + 2), ld(off, i101 + 3));
	float3 n011 = float3(ld(off, i011 + 1), ld(off, i011 + 2), ld(off, i011 + 3));
	float3 n111 = float3(ld(off, i111 + 1), ld(off, i111 + 2), ld(off, i111 + 3));
	float3 nrm  = lerp(lerp(lerp(n000, n100, tx), lerp(n010, n110, tx), ty),
	                   lerp(lerp(n001, n101, tx), lerp(n011, n111, tx), ty), tz);
	return float4(dist, nrm.x, nrm.y, nrm.z);
}

// World-space scalp SDF query: returns (dist_w, nrm_w.xyz), dist_w >= 999 on miss
float4 sample_scalp_sdf_w(uint ssdf_off, int sres, float3 p, float max_d, float inv_scale_bound) {
	float3 pl = float3(dot(constant_buffer.sinv0.xyz, p) + constant_buffer.sinv0.w,
	                   dot(constant_buffer.sinv1.xyz, p) + constant_buffer.sinv1.w,
	                   dot(constant_buffer.sinv2.xyz, p) + constant_buffer.sinv2.w);
	float4 sd = sample_sdf_grid(ssdf_off, sres, constant_buffer.scalp0.xyz, constant_buffer.scalp0.w, pl, max_d * inv_scale_bound);
	if (sd.x >= 999.0) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	float3 nloc = float3(sd.y, sd.z, sd.w);
	float  nll  = length(nloc);
	if (nll <= 0.000001) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	nloc      = nloc / nll;
	float3 nw = constant_buffer.sinv0.xyz * nloc.x + constant_buffer.sinv1.xyz * nloc.y + constant_buffer.sinv2.xyz * nloc.z;
	float  nl = length(nw);
	if (nl <= 0.000001) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	float dist_w = sd.x / nl;
	if (dist_w >= max_d) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	float3 nrm = nw / nl;
	return float4(dist_w, nrm.x, nrm.y, nrm.z);
}

// World-space static collider SDF query: returns (dist, nrm.xyz), dist >= 999 on miss
float4 sample_world_sdf_w(uint wsdf_off, int wres, float3 p, float max_d) {
	float4 wd = sample_sdf_grid(wsdf_off, wres, constant_buffer.world0.xyz, constant_buffer.world0.w, p, max_d);
	if (wd.x >= 999.0) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	float3 nrm = float3(wd.y, wd.z, wd.w);
	float  nl  = length(nrm);
	if (nl <= 0.000001) {
		return float4(1000.0, 0.0, 0.0, 0.0);
	}
	nrm = nrm / nl;
	return float4(wd.x, nrm.x, nrm.y, nrm.z);
}

// Analytical sphere/OBB collider test: returns (pen, nrm.xyz); pen < -0.5 indicates no contact
float4 collide_body(uint bod_off, int bo, float3 p, float thickness, float skin) {
	float3 bpos  = float3(ld(bod_off, bo + 0), ld(bod_off, bo + 1), ld(bod_off, bo + 2));
	float  btype = ld(bod_off, bo + 3);
	float3 bhalf = float3(ld(bod_off, bo + 4), ld(bod_off, bo + 5), ld(bod_off, bo + 6));
	if (btype < 0.5) {
		float3 d    = p - bpos;
		float  d2   = dot(d, d);
		float  minr = bhalf.x + thickness;
		float  lim  = minr + skin;
		if (d2 < lim * lim && d2 > 0.000000000001) {
			float  dl = sqrt(d2);
			float3 n  = d / dl;
			return float4(max(minr - dl, 0.0), n.x, n.y, n.z);
		}
		return float4(-1.0, 0.0, 0.0, 0.0);
	}
	float3 rel = p - bpos;
	float  rr  = length(bhalf) + thickness + skin;
	if (dot(rel, rel) > rr * rr) {
		return float4(-1.0, 0.0, 0.0, 0.0);
	}
	float4 bquat   = float4(ld(bod_off, bo + 8), ld(bod_off, bo + 9), ld(bod_off, bo + 10), ld(bod_off, bo + 11));
	float3 loc     = qrot_inv(bquat, rel);
	float3 clamped = clamp(loc, -bhalf, bhalf);
	float3 diff    = loc - clamped;
	float  d2      = dot(diff, diff);
	if (d2 > 0.00000001) {
		float lim = thickness + skin;
		if (d2 < lim * lim) {
			float  dl = sqrt(d2);
			float3 n  = qrot(bquat, diff / dl);
			return float4(max(thickness - dl, 0.0), n.x, n.y, n.z);
		}
		return float4(-1.0, 0.0, 0.0, 0.0);
	}
	float  dx  = bhalf.x - abs(loc.x);
	float  dy  = bhalf.y - abs(loc.y);
	float  dz  = bhalf.z - abs(loc.z);
	float3 ax  = float3(0.0, 0.0, 0.0);
	float  pen = 0.0;
	if (dx <= dy && dx <= dz) {
		if (loc.x < 0.0) { ax.x = -1.0; } else { ax.x = 1.0; }
		pen = dx + thickness;
	}
	else if (dy <= dz) {
		if (loc.y < 0.0) { ax.y = -1.0; } else { ax.y = 1.0; }
		pen = dy + thickness;
	}
	else {
		if (loc.z < 0.0) { ax.z = -1.0; } else { ax.z = 1.0; }
		pen = dz + thickness;
	}
	float3 n = qrot(bquat, ax);
	return float4(pen, n.x, n.y, n.z);
}

// Register-carried symmetric Gauss-Seidel distance sweep (halves SSBO traffic vs naive per-edge read/write)
void solve_dist_sweep(uint pos_off, int base, int segs, float seg_len) {
	float3 pa = ld3(pos_off, base);
	for (int j = 1; j < segs; j += 1) {
		float3 pb  = ld3(pos_off, base + j);
		float3 d   = pb - pa;
		float  len = length(d);
		if (len > 0.000001) {
			float err = (len - seg_len) / len;
			if (j == 1) {
				pb = pb - d * err;
			}
			else {
				float3 c = d * (err * 0.5);
				pa       = pa + c;
				pb       = pb - c;
			}
		}
		if (j > 1) {
			st3(pos_off, base + j - 1, pa);
		}
		pa = pb;
	}
	st3(pos_off, base + segs - 1, pa);

	float3 pb = pa;
	for (int j = segs - 1; j >= 1; j -= 1) {
		float3 pa2 = ld3(pos_off, base + j - 1);
		float3 d   = pb - pa2;
		float  len = length(d);
		if (len > 0.000001) {
			float err = (len - seg_len) / len;
			if (j == 1) {
				pb = pb - d * err;
			}
			else {
				float3 c = d * (err * 0.5);
				pa2      = pa2 + c;
				pb       = pb - c;
			}
		}
		st3(pos_off, base + j, pb);
		pb = pa2;
	}
}

void accum_body_impulse(int bacc_idx, float3 imp, float3 r) {
	if (bacc_idx < 0) {
		return;
	}
	uint   acc = slot(S_BACC);
	uint   o   = uint(bacc_idx * 6);
	float3 tq  = cross(r, imp);
	uint   d0  = atomic_add(data, acc + o + uint(0), to_fixed(imp.x, ACC_SCALE));
	uint   d1  = atomic_add(data, acc + o + uint(1), to_fixed(imp.y, ACC_SCALE));
	uint   d2  = atomic_add(data, acc + o + uint(2), to_fixed(imp.z, ACC_SCALE));
	uint   d3  = atomic_add(data, acc + o + uint(3), to_fixed(tq.x, ACC_SCALE));
	uint   d4  = atomic_add(data, acc + o + uint(4), to_fixed(tq.y, ACC_SCALE));
	uint   d5  = atomic_add(data, acc + o + uint(5), to_fixed(tq.z, ACC_SCALE));
}

float3 wind_gust(float3 p, float t) {
	float a = sin(p.x * 3.7 + t * 4.3) * cos(p.y * 4.1 - t * 3.1);
	float b = sin(p.y * 3.3 + p.z * 2.9 + t * 3.7);
	float c = cos(p.z * 4.7 - p.x * 2.7 + t * 5.1);
	return float3(a, b, c) * 0.25;
}

float4 sample_ocean(float2 xy) {
	float u = (xy.x - constant_buffer.ocean0.x) * constant_buffer.ocean0.z;
	float v = (xy.y - constant_buffer.ocean0.y) * constant_buffer.ocean0.w;
	if (u < 0.0 || v < 0.0 || u > 1.0 || v > 1.0) {
		return float4(0.0, 0.0, -10000.0, 0.0);
	}
	int    n   = int(constant_buffer.ocean1.z + 0.5);
	float  fx  = u * float(n - 1);
	float  fy  = v * float(n - 1);
	int    x0  = min(int(floor(fx)), n - 2);
	int    y0  = min(int(floor(fy)), n - 2);
	float  tx  = fx - float(x0);
	float  ty  = fy - float(y0);
	uint   oc  = slot(S_OCEAN);
	int    i00 = (y0 * n + x0) * 4;
	int    i10 = i00 + 4;
	int    i01 = i00 + n * 4;
	int    i11 = i01 + 4;
	float4 c00 = float4(ld(oc, i00), ld(oc, i00 + 1), ld(oc, i00 + 2), ld(oc, i00 + 3));
	float4 c10 = float4(ld(oc, i10), ld(oc, i10 + 1), ld(oc, i10 + 2), ld(oc, i10 + 3));
	float4 c01 = float4(ld(oc, i01), ld(oc, i01 + 1), ld(oc, i01 + 2), ld(oc, i01 + 3));
	float4 c11 = float4(ld(oc, i11), ld(oc, i11 + 1), ld(oc, i11 + 2), ld(oc, i11 + 3));
	return lerp(lerp(c00, c10, tx), lerp(c01, c11, tx), ty);
}

float hgrid_sample_density(uint hgrid, int res, float3 f) {
	int ix = int(floor(f.x));
	int iy = int(floor(f.y));
	int iz = int(floor(f.z));
	if (ix < 0 || iy < 0 || iz < 0 || ix >= res - 1 || iy >= res - 1 || iz >= res - 1) {
		return 0.0;
	}
	float tx   = f.x - float(ix);
	float ty   = f.y - float(iy);
	float tz   = f.z - float(iz);
	int   sy   = res;
	int   sz   = res * res;
	int   i000 = (ix + sy * (iy + sy * iz)) * 4;
	float c000 = float(data[hgrid + uint(i000)]) * INV_VEL;
	float c100 = float(data[hgrid + uint(i000 + 4)]) * INV_VEL;
	float c010 = float(data[hgrid + uint(i000 + sy * 4)]) * INV_VEL;
	float c110 = float(data[hgrid + uint(i000 + sy * 4 + 4)]) * INV_VEL;
	float c001 = float(data[hgrid + uint(i000 + sz * 4)]) * INV_VEL;
	float c101 = float(data[hgrid + uint(i000 + sz * 4 + 4)]) * INV_VEL;
	float c011 = float(data[hgrid + uint(i000 + (sy + sz) * 4)]) * INV_VEL;
	float c111 = float(data[hgrid + uint(i000 + (sy + sz) * 4 + 4)]) * INV_VEL;
	return lerp(lerp(lerp(c000, c100, tx), lerp(c010, c110, tx), ty),
	            lerp(lerp(c001, c101, tx), lerp(c011, c111, tx), ty), tz);
}

void k_hgrid_clear(int t) {
	uint hgrid = slot(S_HGRID);
	uint o     = uint(t * 4);
	data[hgrid + o + uint(0)] = uint(0);
	data[hgrid + o + uint(1)] = uint(0);
	data[hgrid + o + uint(2)] = uint(0);
	data[hgrid + o + uint(3)] = uint(0);
}

void k_hgrid_splat(int v) {
	int segs = int(constant_buffer.counts.y);
	if (v % segs == 0) {
		return; // Skip pinned roots
	}
	int    res = int(constant_buffer.sdims.z);
	float3 p   = ld3(slot(S_POS), v);
	float3 f   = (p - constant_buffer.hgrid0.xyz) * constant_buffer.hgrid0.w;
	int    ix  = int(floor(f.x));
	int    iy  = int(floor(f.y));
	int    iz  = int(floor(f.z));
	if (ix < 0 || iy < 0 || iz < 0 || ix >= res - 1 || iy >= res - 1 || iz >= res - 1) {
		return;
	}
	float  tx    = f.x - float(ix);
	float  ty    = f.y - float(iy);
	float  tz    = f.z - float(iz);
	float3 vel   = ld3(slot(S_VEL), v);
	uint   hgrid = slot(S_HGRID);

	for (int dz = 0; dz <= 1; dz += 1) {
		float wz = tz;
		if (dz == 0) { wz = 1.0 - tz; }
		for (int dy = 0; dy <= 1; dy += 1) {
			float wy = ty;
			if (dy == 0) { wy = 1.0 - ty; }
			for (int dx = 0; dx <= 1; dx += 1) {
				float wx = tx;
				if (dx == 0) { wx = 1.0 - tx; }
				float w  = wx * wy * wz;
				if (w < 0.001) {
					continue;
				}
				uint o  = uint(((ix + dx) + res * ((iy + dy) + res * (iz + dz))) * 4);
				uint d0 = atomic_add(data, hgrid + o + uint(0), to_fixed(w, VEL_SCALE));
				uint d1 = atomic_add(data, hgrid + o + uint(1), to_fixed(vel.x * w, VEL_SCALE));
				uint d2 = atomic_add(data, hgrid + o + uint(2), to_fixed(vel.y * w, VEL_SCALE));
				uint d3 = atomic_add(data, hgrid + o + uint(3), to_fixed(vel.z * w, VEL_SCALE));
			}
		}
	}
}

void k_step(int s) {
	int   segs      = int(constant_buffer.counts.y);
	int   nbodies   = int(constant_buffer.counts.z);
	int   nfields   = int(constant_buffer.counts.w);
	int   substeps  = int(constant_buffer.flags.x);
	int   sub_idx   = int(constant_buffer.op.w);
	uint  aux       = constant_buffer.flags.w;
	bool  has_ocean = (aux & uint(1)) != uint(0);
	bool  has_ext   = (aux & uint(2)) != uint(0);
	bool  has_hgrid = (aux & uint(4)) != uint(0);
	float sdt       = constant_buffer.grav.w;
	float stiff     = constant_buffer.params.x;
	float damping   = constant_buffer.params.y;
	float friction  = constant_buffer.params.z;
	float thickness = constant_buffer.params.w;
	float vol_str   = constant_buffer.params2.x;
	float sim_time  = constant_buffer.params2.y;
	float pmass     = constant_buffer.params2.z;
	float drag      = constant_buffer.params2.w;
	float adhesion  = constant_buffer.params3.x;

	uint pos_off  = slot(S_POS);
	uint prev_off = slot(S_PREV);
	uint vel_off  = slot(S_VEL);
	uint rest_off = slot(S_REST);
	uint root_off = slot(S_ROOT);

	int    ro         = s * 16;
	float3 prev_rpos  = float3(ld(root_off, ro + 0), ld(root_off, ro + 1), ld(root_off, ro + 2));
	float  seg_len    = ld(root_off, ro + 3);
	float3 curr_rpos  = float3(ld(root_off, ro + 4), ld(root_off, ro + 5), ld(root_off, ro + 6));
	float  frame_dt   = max(ld(root_off, ro + 7), 0.0001);
	float4 prev_rquat = float4(ld(root_off, ro + 8), ld(root_off, ro + 9), ld(root_off, ro + 10), ld(root_off, ro + 11));
	float4 curr_rquat = float4(ld(root_off, ro + 12), ld(root_off, ro + 13), ld(root_off, ro + 14), ld(root_off, ro + 15));

	float  inv_sub  = 1.0 / float(max(substeps, 1));
	float  alpha0   = float(sub_idx) * inv_sub;
	float  alpha    = float(sub_idx + 1) * inv_sub;
	float3 rpos0    = lerp(prev_rpos, curr_rpos, alpha0);
	float3 rpos     = lerp(prev_rpos, curr_rpos, alpha);
	float4 rquat0   = qnlerp(prev_rquat, curr_rquat, alpha0);
	float4 rquat    = qnlerp(prev_rquat, curr_rquat, alpha);
	float3 rvel     = (curr_rpos - prev_rpos) / frame_dt;
	float  r_move2  = dot(curr_rpos - prev_rpos, curr_rpos - prev_rpos);
	float  q_move   = 1.0 - abs(dot(prev_rquat, curr_rquat));
	bool   head_mov = r_move2 > 0.0000000001 || q_move > 0.0000001;
	float4 dq       = float4(0.0, 0.0, 0.0, 1.0);
	float4 dq_inv   = float4(0.0, 0.0, 0.0, 1.0);
	if (head_mov) {
		dq        = qmul(rquat, float4(-rquat0.x, -rquat0.y, -rquat0.z, rquat0.w));
		float dql = length(dq);
		if (dql > 0.000001) {
			dq = dq / dql;
		}
		else {
			dq = float4(0.0, 0.0, 0.0, 1.0);
		}
		if (dq.w < 0.0) {
			dq = -dq;
		}
		dq_inv = float4(-dq.x, -dq.y, -dq.z, dq.w);
	}

	int base = s * segs;
	st3(prev_off, base, ld3(pos_off, base));
	st3(pos_off, base, rpos);
	st3(vel_off, base, rvel);

	uint  bod_off         = slot(S_BODIES);
	uint  ssdf_off        = slot(S_SCALP_SDF);
	uint  wsdf_off        = slot(S_WORLD_SDF);
	int   sres            = int(constant_buffer.sdims.x);
	int   wres            = int(constant_buffer.sdims.y);
	bool  has_ssdf        = constant_buffer.flags.y != uint(0);
	bool  has_wsdf        = constant_buffer.flags.z != uint(0);
	float keep            = 1.0 - clamp((damping * 8.0 + 0.4) * sdt, 0.0, 0.95);
	float inv_scale_bound = sqrt(dot(constant_buffer.sinv0.xyz, constant_buffer.sinv0.xyz) +
	                             dot(constant_buffer.sinv1.xyz, constant_buffer.sinv1.xyz) +
	                             dot(constant_buffer.sinv2.xyz, constant_buffer.sinv2.xyz));
	float scalp_cell_w    = 1.7320508 / max(constant_buffer.scalp0.w * inv_scale_bound, 0.0001);
	float adh_r           = max(thickness * 6.0, scalp_cell_w * 4.0);

	// 1. Predict free vertices (j = 1 .. segs - 1)
	float3 gvec    = constant_buffer.grav.xyz;
	uint   fld_off = slot(S_FIELDS);
	uint   ext_off = slot(S_EXT);
	uint   hgrid   = slot(S_HGRID);
	int    hres    = int(constant_buffer.sdims.z);
	float  hinv    = constant_buffer.hgrid0.w;

	for (int j = 1; j < segs; j += 1) {
		int    vi      = base + j;
		float3 p       = ld3(pos_off, vi);
		float3 v       = ld3(vel_off, vi);
		float  c       = 0.0;
		float3 carry   = float3(0.0, 0.0, 0.0);
		float3 p_start = p;
		if (head_mov && adhesion > 0.0001) {
			float t_str  = float(j) / float(max(segs - 1, 1));
			float root_w = 1.0 - t_str;
			float zone   = root_w * root_w;
			if (has_ssdf) {
				float4 sd0 = sample_scalp_sdf_w(ssdf_off, sres, p, thickness + adh_r, inv_scale_bound);
				if (sd0.x < thickness + adh_r) {
					float prox = clamp(1.0 - max(sd0.x - thickness, 0.0) / adh_r, 0.0, 1.0);
					prox       = prox * prox * (3.0 - 2.0 * prox);
					zone       = max(zone, prox);
				}
			}
			float c_tip  = adhesion * adhesion;
			float c_head = 1.0 - (1.0 - adhesion) * (1.0 - adhesion);
			c            = clamp(lerp(c_tip, c_head, zone), 0.0, 1.0);
			float3 p_rig = rpos + qrot(dq, p - rpos0);
			carry        = (p_rig - p) * c;
			p_start      = p + carry;
			float4 dq_c  = qnlerp(float4(0.0, 0.0, 0.0, 1.0), dq, c);
			v            = qrot(dq_c, v);
		}
		st3(prev_off, vi, p_start);
		float3 v_world = v + carry / sdt;

		float3 acc  = gvec;
		float3 wsum = float3(0.0, 0.0, 0.0);
		for (int f = 0; f < nfields; f += 1) {
			int    fo      = f * 8;
			float3 fpos    = float3(ld(fld_off, fo + 0), ld(fld_off, fo + 1), ld(fld_off, fo + 2));
			float  is_wind = ld(fld_off, fo + 3);
			float3 fdir    = float3(ld(fld_off, fo + 4), ld(fld_off, fo + 5), ld(fld_off, fo + 6));
			float  fstr    = ld(fld_off, fo + 7);
			if (is_wind > 0.5) {
				wsum = wsum + fdir * fstr;
			}
			else {
				float3 d  = fpos - p_start;
				float  d2 = dot(d, d);
				acc       = acc + d * (fstr / (max(d2, 0.25) * sqrt(d2 + 0.000000000001)));
			}
		}

		float wlen = length(wsum);
		if (wlen > 0.0001) {
			acc = acc + ((wsum + wind_gust(p_start, sim_time) * wlen) - v_world) * drag;
		}
		else if (drag > 0.0) {
			acc = acc - v * (drag * 0.15);
		}
		v = v + acc * sdt;

		if (has_ext) {
			int   eo  = vi * 4;
			float wet = ld(ext_off, eo + 3);
			if (wet > 0.0001) {
				float3 eu = float3(ld(ext_off, eo + 0), ld(ext_off, eo + 1), ld(ext_off, eo + 2));
				v         = v + (eu - (v + carry / sdt)) * (min(8.0 * sdt, 1.0) * min(wet, 1.0));
			}
		}

		if (has_ocean) {
			float4 od    = sample_ocean(p_start.xy);
			float  depth = constant_buffer.ocean1.x + od.z - p_start.z;
			if (depth > 0.0) {
				float sub = min(depth / max(thickness * 4.0, 0.05), 1.0);
				v         = v + (float3(0.0, 0.0, od.w) - (v + carry / sdt)) * (min(10.0 * sdt, 1.0) * sub);
				v.z       = v.z - gvec.z * sub * clamp(constant_buffer.ocean1.y * 0.45, 0.0, 1.2) * sdt;
			}
		}

		// Smooth trilinear Eulerian hair-hair grid: friction/clumping + gentle volume pressure
		if (has_hgrid && vol_str > 0.0) {
			float3 gf = (p - constant_buffer.hgrid0.xyz) * hinv;
			int    gx = int(floor(gf.x));
			int    gy = int(floor(gf.y));
			int    gz = int(floor(gf.z));
			if (gx >= 1 && gy >= 1 && gz >= 1 && gx < hres - 2 && gy < hres - 2 && gz < hres - 2) {
				int   gc  = (gx + hres * (gy + hres * gz)) * 4;
				float cnt = float(data[hgrid + uint(gc)]) * INV_VEL;
				if (cnt > 1.0) {
					float3 avg_v = float3(float(int(data[hgrid + uint(gc + 1)])), float(int(data[hgrid + uint(gc + 2)])),
					                      float(int(data[hgrid + uint(gc + 3)]))) * (INV_VEL / cnt);
					v            = v + (avg_v - v) * clamp(vol_str * 6.0 * sdt, 0.0, 0.35);
				}
				float dx = hgrid_sample_density(hgrid, hres, gf + float3(0.5, 0.0, 0.0)) - hgrid_sample_density(hgrid, hres, gf - float3(0.5, 0.0, 0.0));
				float dy = hgrid_sample_density(hgrid, hres, gf + float3(0.0, 0.5, 0.0)) - hgrid_sample_density(hgrid, hres, gf - float3(0.0, 0.5, 0.0));
				float dz = hgrid_sample_density(hgrid, hres, gf + float3(0.0, 0.0, 0.5)) - hgrid_sample_density(hgrid, hres, gf - float3(0.0, 0.0, 0.5));
				float3 grad = float3(dx, dy, dz);
				float  gl   = length(grad);
				if (gl > 0.01) {
					v = v - (grad / gl) * (min(gl * 0.35 * vol_str, 2.0) * sdt);
				}
			}
		}

		st3(pos_off, vi, p_start + v * sdt);
		// Reuse S_VEL during PBD iterations to track per-vertex (pen_acc, fric_used, follow_c)
		st3(vel_off, vi, float3(0.0, 0.0, c));
	}

	// 2. Shape stiffness + Symmetric Gauss-Seidel PBD + Collisions

	// 2a. Conservative symmetric root shape stiffness + 2-hop PBD bending stiffness
	if (stiff > 0.0) {
		float  s3 = stiff * stiff * stiff;
		float3 pa = ld3(pos_off, base);
		for (int j = 1; j < segs; j += 1) {
			int    vi       = base + j;
			float3 pb       = ld3(pos_off, vi);
			float3 rest_seg = qrot(rquat, ld3(rest_off, vi));
			float  w_root   = 1.0 - float(j - 1) / float(max(segs - 1, 1));
			w_root          = w_root * w_root * w_root;
			float  ks       = clamp(s3 * w_root * 6000.0 * sdt * sdt, 0.0, 0.35);
			if (ks > 0.000001) {
				float3 err = (pa + rest_seg) - pb;
				if (j == 1) {
					pb = pb + err * ks;
				}
				else {
					float3 c = err * (ks * 0.5);
					pa       = pa - c;
					pb       = pb + c;
				}
			}
			if (j > 1) {
				st3(pos_off, vi - 1, pa);
			}
			pa = pb;
		}
		st3(pos_off, base + segs - 1, pa);
	}
	float kb = clamp(0.06 + 0.40 * stiff * stiff, 0.0, 0.50);
	for (int j = 0; j < segs - 2; j += 1) {
		int    va     = base + j;
		int    vc     = base + j + 2;
		float3 pa     = ld3(pos_off, va);
		float3 pc     = ld3(pos_off, vc);
		float  rest_d = length(ld3(rest_off, va + 1) + ld3(rest_off, va + 2));
		float3 d      = pc - pa;
		float  len    = length(d);
		if (len < rest_d && len > 0.000001) {
			float err = (rest_d - len) / len;
			if (j == 0) {
				st3(pos_off, vc, pc + d * (err * kb));
			}
			else {
				float3 c = d * (err * kb * 0.5);
				st3(pos_off, va, pa - c);
				st3(pos_off, vc, pc + c);
			}
		}
	}

	// 2b. 4 outer iterations x 2 symmetric Gauss-Seidel distance sweeps (= 8 sweeps) interleaved with SDF/body collisions,
	// position-level Coulomb friction, and final-iteration zero-bounce normal clamping + rigid-body impulse writeback
	for (int iter = 0; iter < 4; iter += 1) {
		solve_dist_sweep(pos_off, base, segs, seg_len);
		solve_dist_sweep(pos_off, base, segs, seg_len);
		if (!has_ssdf && !has_wsdf && nbodies == 0) {
			continue;
		}
		bool is_last = iter == 3;
		// Segment-midpoint push-out before vertex pass on iter 1 & 3 so segments never slice thin ears/nose/shoulders
		if ((has_ssdf || has_wsdf) && (iter == 1 || is_last)) {
			for (int j = 2; j < segs; j += 1) {
				int    va    = base + j - 1;
				int    vb    = base + j;
				float3 pa    = ld3(pos_off, va);
				float3 pb    = ld3(pos_off, vb);
				float3 pm    = (pa + pb) * 0.5;
				float  m_pen = 0.0;
				if (has_ssdf) {
					float4 sd = sample_scalp_sdf_w(ssdf_off, sres, pm, thickness, inv_scale_bound);
					if (sd.x < thickness) {
						float  pen  = thickness - sd.x;
						float3 push = float3(sd.y, sd.z, sd.w) * pen;
						pa          = pa + push;
						pb          = pb + push;
						pm          = pm + push;
						m_pen       = m_pen + pen;
					}
				}
				if (has_wsdf) {
					float4 wd = sample_world_sdf_w(wsdf_off, wres, pm, thickness);
					if (wd.x < thickness) {
						float  pen  = thickness - wd.x;
						float3 push = float3(wd.y, wd.z, wd.w) * pen;
						pa          = pa + push;
						pb          = pb + push;
						m_pen       = m_pen + pen;
					}
				}
				if (m_pen > 0.0) {
					float3 fsa = ld3(vel_off, va);
					float3 fsb = ld3(vel_off, vb);
					st3(vel_off, va, float3(fsa.x + m_pen, fsa.y, fsa.z));
					st3(vel_off, vb, float3(fsb.x + m_pen, fsb.y, fsb.z));
					st3(pos_off, va, pa);
					st3(pos_off, vb, pb);
				}
			}
		}

		for (int j = 1; j < segs; j += 1) {
			int    vi       = base + j;
			float3 p        = ld3(pos_off, vi);
			float3 p_pre    = p;
			float3 orig     = ld3(prev_off, vi);
			float3 fstate   = ld3(vel_off, vi);
			float  pen_acc  = fstate.x;
			float  fric_use = fstate.y;
			float  c        = fstate.z;
			float3 dp_scalp = float3(0.0, 0.0, 0.0);
			if (head_mov) {
				float3 p_rig_prev = rpos0 + qrot(dq_inv, p - rpos);
				dp_scalp          = p - p_rig_prev;
			}
			float3 carry     = dp_scalp * c;
			float3 v_carry   = carry / sdt;
			float3 hit_n     = float3(0.0, 0.0, 0.0);
			float3 hit_vel   = float3(0.0, 0.0, 0.0);
			bool   in_cnt    = false;
			bool   hit_scalp = false;
			float  min_d     = thickness;
			if (j == 1) { min_d = thickness * 0.35; }
			float skin = 0.0;
			if (is_last || pen_acc > 0.0 || (head_mov && adhesion > 0.0)) { skin = 0.002; }

			if (has_ssdf) {
				float4 sd = sample_scalp_sdf_w(ssdf_off, sres, p, min_d + skin, inv_scale_bound);
				if (sd.x < min_d + skin) {
					float3 nrm = float3(sd.y, sd.z, sd.w);
					if (sd.x < min_d) {
						float pen = min_d - sd.x;
						p         = p + nrm * pen;
						pen_acc   = pen_acc + pen;
					}
					hit_n     = nrm;
					hit_vel   = (dp_scalp - carry) / sdt;
					in_cnt    = true;
					hit_scalp = true;
				}
			}
			if (has_wsdf) {
				float4 wd = sample_world_sdf_w(wsdf_off, wres, p, thickness + skin);
				if (wd.x < thickness + skin) {
					float3 nrm = float3(wd.y, wd.z, wd.w);
					if (wd.x < thickness) {
						float pen = thickness - wd.x;
						p         = p + nrm * pen;
						pen_acc   = pen_acc + pen;
					}
					hit_n     = nrm;
					hit_vel   = -v_carry;
					in_cnt    = true;
					hit_scalp = false;
				}
			}
			for (int b = 0; b < nbodies; b += 1) {
				int    bo    = b * 20;
				float  bskin = 0.0;
				if (is_last) { bskin = 0.002; }
				float4 hit = collide_body(bod_off, bo, p, thickness, bskin);
				if (hit.x >= 0.0 && (is_last || hit.x > 0.0)) {
					float3 b_n  = float3(hit.y, hit.z, hit.w);
					float3 bpos = float3(ld(bod_off, bo + 0), ld(bod_off, bo + 1), ld(bod_off, bo + 2));
					float3 bvel = float3(ld(bod_off, bo + 12), ld(bod_off, bo + 13), ld(bod_off, bo + 14));
					float3 bang = float3(ld(bod_off, bo + 16), ld(bod_off, bo + 17), ld(bod_off, bo + 18));
					if (hit.x > 0.0) {
						p       = p + b_n * hit.x;
						pen_acc = pen_acc + hit.x;
					}
					float3 arm  = p - bpos;
					float3 cvel = bvel + cross(bang, arm);
					hit_n       = b_n;
					hit_vel     = cvel - v_carry;
					in_cnt      = true;
					hit_scalp   = false;
					if (is_last) {
						float bim   = ld(bod_off, bo + 7);
						float bidxf = ld(bod_off, bo + 15);
						int   bidx  = int(bidxf - 0.5);
						if (bidxf >= 0.0) { bidx = int(bidxf + 0.5); }
						if (bim > 0.0 && bidx >= 0) {
							float3 pvel = (p_pre - orig + carry) / sdt;
							float  vn   = dot(pvel - cvel, b_n);
							if (vn < 0.0) {
								accum_body_impulse(bidx, b_n * (pmass * max(vn, -10.0)), arm);
							}
						}
					}
				}
			}

			float eff_pen = pen_acc;
			if (hit_scalp && head_mov && adhesion > 0.0) {
				eff_pen = eff_pen + adhesion * 2.5 * length(dp_scalp);
			}
			if (in_cnt && friction > 0.0 && eff_pen > 0.0) {
				float3 dp_rel  = (p - orig) - hit_vel * sdt;
				float3 dp_tang = dp_rel - hit_n * dot(dp_rel, hit_n);
				float  tlen    = length(dp_tang);
				float  avail   = max(friction * eff_pen - fric_use, 0.0);
				if (tlen > 0.0000001 && avail > 0.0) {
					float3 fdp = dp_tang;
					if (tlen <= avail) {
						fric_use = fric_use + tlen;
					}
					else {
						fdp      = dp_tang * (avail / tlen);
						fric_use = fric_use + avail;
					}
					p     = p - fdp;
					p_pre = p_pre - fdp;
				}
			}
			if (is_last && in_cnt) {
				float3 dp_in  = p_pre - orig;
				float  dn_rel = dot(dp_in - hit_vel * sdt, hit_n);
				float3 dp_out = dp_in;
				if (dn_rel < 0.0) {
					dp_out = dp_out - hit_n * dn_rel;
				}
				else if (pen_acc > 0.0) {
					dp_out = dp_out - hit_n * min(dn_rel, pen_acc);
				}
				st3(prev_off, vi, p - dp_out);
			}
			st3(vel_off, vi, float3(pen_acc, fric_use, c));
			st3(pos_off, vi, p);
		}
	}

	// 3. Derive PBD velocities cleanly (zero energy injection at rest)
	for (int j = 1; j < segs; j += 1) {
		int    vi = base + j;
		float3 v  = (ld3(pos_off, vi) - ld3(prev_off, vi)) * (keep / sdt);
		float  vl = length(v);
		if (vl > 25.0) {
			v = v * (25.0 / vl);
		}
		st3(vel_off, vi, v);
	}
}

#[compute, threads(64, 1, 1)]
void hair() {
	uint3 id = dispatch_thread_id();
	int   t  = int(id.y * constant_buffer.op.z + id.x);
	if (t >= int(constant_buffer.op.y)) {
		return;
	}
	int k = int(constant_buffer.op.x);
	if (k == K_STEP) {
		k_step(t);
	}
	else if (k == K_HGRID_CLEAR) {
		k_hgrid_clear(t);
	}
	else if (k == K_HGRID_SPLAT) {
		k_hgrid_splat(t);
	}
}
