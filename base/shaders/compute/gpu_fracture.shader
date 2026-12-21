
cbuffer constant_buffer {
	uint4  op;     // kernel, items, threads per row, np_main
	uint4  counts; // np, max_contacts, has_ground, rb_count
	float4 grav;   // gx, gy, gz, dt
	float4 params; // inv_cell, friction, restitution, ground_z
	float4 ground; // ground_nx, ground_ny, ground_nz, shrink
};

uint data[];

// Buffer header slot indices (stored at data[0..15])
const int S_ST   = 0;  // np * 16 floats: pos3, quat4, vel3, angvel3, released, sleeping, still
const int S_PROP = 1;  // np * 4 floats: inv_mass, inv_inertia, rp, rad
const int S_META = 2;  // np * 4 uints: sk, gs, ge, parent (0xffffffff if none)
const int S_LP   = 3;  // np * 12 * 3 floats: local collision spheres
const int S_LG   = 4;  // ng * 3 floats: local ground points
const int S_HCNT = 5;  // 2048 uints: spatial hash bucket counts
const int S_HBKT = 6;  // 2048 * 16 uints: spatial hash bucket body indices
const int S_NC   = 7;  // 1 uint: active contact count
const int S_CT   = 8;  // max_contacts * 16 floats: a, b, n3, ra3, rb3, depth, bounce, jn, jt, pad
const int S_ACC  = 9;  // np * 8 ints: fixed-point dv3, dw3, count, touch
const int S_RB   = 10; // rb_count * 20 floats: pos3, type, half3, inv_mass, quat4, vel3, bacc_idx, angvel3, pad

const int K_FORCES    = 0;
const int K_CLEAR     = 1;
const int K_HASH      = 2;
const int K_DETECT    = 3;
const int K_SOLVE     = 4;
const int K_APPLY     = 5;
const int K_INTEGRATE = 6;

const int   HASH_MASK  = 2047;
const int   HASH_CAP   = 32;
const float ACC_SCALE  = 16384.0;
const float INV_ACC    = 0.00006103515625; // 1 / 16384

uint slot(int s) {
	return data[uint(s)];
}

float ld(uint off, int i) {
	return asfloat(data[off + uint(i)]);
}

void st(uint off, int i, float v) {
	data[off + uint(i)] = asuint(v);
}

uint to_fixed(float v) {
	return uint(int(floor(clamp(v * ACC_SCALE, -2000000000.0, 2000000000.0) + 0.5)));
}

float3 qrot(float4 q, float3 v) {
	float3 t = cross(q.xyz, v) * 2.0;
	return v + t * q.w + cross(q.xyz, t);
}

float3 qrot_inv(float4 q, float3 v) {
	float3 qv = -q.xyz;
	float3 t  = cross(qv, v) * 2.0;
	return v + t * q.w + cross(qv, t);
}

// Analytical sphere/OBB collider test: returns (pen, nrm.xyz); pen < -0.5 indicates no contact
float4 collide_rb(uint rb_off, int bo, float3 p, float radius) {
	float3 bpos  = float3(ld(rb_off, bo + 0), ld(rb_off, bo + 1), ld(rb_off, bo + 2));
	float  btype = ld(rb_off, bo + 3);
	float3 bhalf = float3(ld(rb_off, bo + 4), ld(rb_off, bo + 5), ld(rb_off, bo + 6));
	if (btype < 0.5) {
		float3 d    = p - bpos;
		float  d2   = dot(d, d);
		float  minr = bhalf.x + radius;
		if (d2 < minr * minr) {
			if (d2 > 0.000000000001) {
				float  dl = sqrt(d2);
				float3 n  = d / dl;
				return float4(minr - dl, n.x, n.y, n.z);
			}
			return float4(minr, 0.0, 0.0, 1.0);
		}
		return float4(-1.0, 0.0, 0.0, 0.0);
	}
	float3 rel = p - bpos;
	float  rr  = length(bhalf) + radius;
	if (dot(rel, rel) > rr * rr) {
		return float4(-1.0, 0.0, 0.0, 0.0);
	}
	float4 bquat   = float4(ld(rb_off, bo + 8), ld(rb_off, bo + 9), ld(rb_off, bo + 10), ld(rb_off, bo + 11));
	float3 loc     = qrot_inv(bquat, rel);
	float3 clamped = clamp(loc, -bhalf, bhalf);
	float3 diff    = loc - clamped;
	float  d2      = dot(diff, diff);
	if (d2 > 0.00000001) {
		if (d2 < radius * radius) {
			float  dl = sqrt(d2);
			float3 n  = qrot(bquat, diff / dl);
			return float4(radius - dl, n.x, n.y, n.z);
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
		pen = dx + radius;
	}
	else if (dy <= dz) {
		if (loc.y < 0.0) { ax.y = -1.0; } else { ax.y = 1.0; }
		pen = dy + radius;
	}
	else {
		if (loc.z < 0.0) { ax.z = -1.0; } else { ax.z = 1.0; }
		pen = dz + radius;
	}
	float3 n = qrot(bquat, ax);
	return float4(pen, n.x, n.y, n.z);
}

bool is_dynamic(int b) {
	uint s = slot(S_ST);
	return ld(s, b * 16 + 13) > 0.5 && ld(s, b * 16 + 14) < 0.5;
}

float3 body_pos(int b) {
	uint s = slot(S_ST);
	return float3(ld(s, b * 16), ld(s, b * 16 + 1), ld(s, b * 16 + 2));
}

float4 body_quat(int b) {
	uint s = slot(S_ST);
	return float4(ld(s, b * 16 + 3), ld(s, b * 16 + 4), ld(s, b * 16 + 5), ld(s, b * 16 + 6));
}

float3 body_vel(int b) {
	uint s = slot(S_ST);
	return float3(ld(s, b * 16 + 7), ld(s, b * 16 + 8), ld(s, b * 16 + 9));
}

float3 body_angvel(int b) {
	uint s = slot(S_ST);
	return float3(ld(s, b * 16 + 10), ld(s, b * 16 + 11), ld(s, b * 16 + 12));
}

float inv_mass(int b) {
	if (b < 0 || !is_dynamic(b)) {
		return 0.0;
	}
	return ld(slot(S_PROP), b * 4);
}

float inv_inertia(int b) {
	if (b < 0 || !is_dynamic(b)) {
		return 0.0;
	}
	return ld(slot(S_PROP), b * 4 + 1);
}

uint hash_cell(int cx, int cy, int cz) {
	uint h = (uint(cx) * uint(73856093)) ^ (uint(cy) * uint(19349663)) ^ (uint(cz) * uint(83492791));
	return h & uint(HASH_MASK);
}

float3 sphere_world(int b, int i, float3 pos, float4 q) {
	uint lp = slot(S_LP);
	int  o  = (b * 12 + i) * 3;
	return pos + qrot(q, float3(ld(lp, o), ld(lp, o + 1), ld(lp, o + 2)));
}

void push_contact(int a, int b, float3 n, float3 pt, float depth) {
	uint nc_slot = slot(S_NC);
	uint ci      = atomic_add(data, nc_slot, uint(1));
	if (ci >= constant_buffer.counts.y) {
		return;
	}
	float3 pb = body_pos(b);
	float3 rb = pt - pb;
	float3 ra = float3(0.0, 0.0, 0.0);
	float3 vb = body_vel(b) + cross(body_angvel(b), rb);
	float3 va = float3(0.0, 0.0, 0.0);
	if (a >= 0) {
		float3 pa = body_pos(a);
		ra        = pt - pa;
		va        = body_vel(a) + cross(body_angvel(a), ra);
	}
	else if (a <= -2) {
		uint   rb = slot(S_RB);
		int    bo = (-a - 2) * 20;
		float3 rp = float3(ld(rb, bo + 0), ld(rb, bo + 1), ld(rb, bo + 2));
		float3 rv = float3(ld(rb, bo + 12), ld(rb, bo + 13), ld(rb, bo + 14));
		float3 rw = float3(ld(rb, bo + 16), ld(rb, bo + 17), ld(rb, bo + 18));
		ra        = pt - rp;
		va        = rv + cross(rw, ra);
	}
	float vn     = dot(vb - va, n);
	float rest   = constant_buffer.params.z;
	float bounce = 0.0;
	if (vn < -1.2) {
		bounce = -rest * vn;
	}

	uint ct = slot(S_CT);
	int  o  = int(ci) * 16;
	st(ct, o + 0, float(a));
	st(ct, o + 1, float(b));
	st(ct, o + 2, n.x);
	st(ct, o + 3, n.y);
	st(ct, o + 4, n.z);
	st(ct, o + 5, ra.x);
	st(ct, o + 6, ra.y);
	st(ct, o + 7, ra.z);
	st(ct, o + 8, rb.x);
	st(ct, o + 9, rb.y);
	st(ct, o + 10, rb.z);
	st(ct, o + 11, depth);
	st(ct, o + 12, bounce);
	st(ct, o + 13, 0.0);
	st(ct, o + 14, 0.0);
	st(ct, o + 15, 0.0);

	// Mark touch flag for sleep test
	uint acc = slot(S_ACC);
	data[acc + uint(b * 8 + 7)] = uint(1);
	if (a >= 0) {
		data[acc + uint(a * 8 + 7)] = uint(1);
	}
}

void k_forces(int b) {
	uint acc = slot(S_ACC);
	for (int k = 0; k < 8; k += 1) {
		data[acc + uint(b * 8 + k)] = uint(0);
	}
	if (!is_dynamic(b)) {
		return;
	}
	uint  s  = slot(S_ST);
	float dt = constant_buffer.grav.w;
	st(s, b * 16 + 7, ld(s, b * 16 + 7) + constant_buffer.grav.x * dt);
	st(s, b * 16 + 8, ld(s, b * 16 + 8) + constant_buffer.grav.y * dt);
	st(s, b * 16 + 9, ld(s, b * 16 + 9) + constant_buffer.grav.z * dt);
}

void k_clear(int t) {
	if (t < 2048) {
		data[slot(S_HCNT) + uint(t)] = uint(0);
	}
	if (t == 0) {
		data[slot(S_NC)] = uint(0);
	}
}

void k_hash(int b) {
	// Only main structural chunks go into the hash (debris only collides against main chunks + ground)
	if (b >= int(constant_buffer.op.w)) {
		return;
	}
	float3 p    = body_pos(b);
	float  invc = constant_buffer.params.x;
	int    cx   = int(floor(p.x * invc));
	int    cy   = int(floor(p.y * invc));
	int    cz   = int(floor(p.z * invc));
	uint   h    = hash_cell(cx, cy, cz);
	uint   idx  = atomic_add(data, slot(S_HCNT) + h, uint(1));
	if (idx < uint(HASH_CAP)) {
		data[slot(S_HBKT) + h * uint(HASH_CAP) + idx] = uint(b);
	}
}

void k_detect(int a) {
	uint s       = slot(S_ST);
	int  np_main = int(constant_buffer.op.w);
	if (a >= np_main && ld(s, a * 16 + 13) < 0.5) {
		return;
	}
	bool   da   = is_dynamic(a);
	float3 pa   = body_pos(a);
	float4 qa   = body_quat(a);
	uint   prop = slot(S_PROP);
	uint   meta = slot(S_META);
	float  rpa  = ld(prop, a * 4 + 2);
	float  rada = ld(prop, a * 4 + 3);
	int    ska  = int(data[meta + uint(a * 4)]);
	int    gsa  = int(data[meta + uint(a * 4 + 1)]);
	int    gea  = int(data[meta + uint(a * 4 + 2)]);
	uint   para = data[meta + uint(a * 4 + 3)];

	// 1. Ground plane contacts (analytic plane z = ground_z)
	if (da && constant_buffer.counts.z != uint(0)) {
		float  gz = constant_buffer.params.w;
		float3 gn = constant_buffer.ground.xyz;
		if (pa.z - rada < gz + 0.02) {
			uint lg = slot(S_LG);
			for (int i = gsa; i < gea; i += 1) {
				float3 gp    = pa + qrot(qa, float3(ld(lg, i * 3), ld(lg, i * 3 + 1), ld(lg, i * 3 + 2)));
				float  depth = gz - gp.z;
				if (depth > -0.005) {
					push_contact(-1, a, gn, gp, depth);
				}
			}
		}
	}

	// 2. Chunk-chunk contacts via 27-cell spatial hash neighborhood
	float invc = constant_buffer.params.x;
	int   cx   = int(floor(pa.x * invc));
	int   cy   = int(floor(pa.y * invc));
	int   cz   = int(floor(pa.z * invc));
	uint  hcnt = slot(S_HCNT);
	uint  hbkt = slot(S_HBKT);

	for (int dz = -1; dz <= 1; dz += 1) {
		for (int dy = -1; dy <= 1; dy += 1) {
			for (int dx = -1; dx <= 1; dx += 1) {
				uint h   = hash_cell(cx + dx, cy + dy, cz + dz);
				int  cnt = int(min(data[hcnt + h], uint(HASH_CAP)));
				for (int k = 0; k < cnt; k += 1) {
					int b = int(data[hbkt + h * uint(HASH_CAP) + uint(k)]);
					// Main-main pairs checked once (b > a); debris (a >= np_main) checks all main chunks b < np_main
					if (a < np_main && b <= a) {
						continue;
					}
					uint parb = data[meta + uint(b * 4 + 3)];
					if (para == uint(b) || parb == uint(a)) {
						continue;
					}
					bool db = is_dynamic(b);
					if (!da && !db) {
						continue;
					}
					float3 pb   = body_pos(b);
					float  radb = ld(prop, b * 4 + 3);
					float3 dp   = pb - pa;
					float  rr   = rada + radb;
					if (dot(dp, dp) > rr * rr) {
						continue;
					}
					// Wake sleeping chunk on energetic hit
					if (!da || !db) {
						int other = b;
						int rest  = a;
						if (da) {
							other = a;
							rest  = b;
						}
						float3 vo = body_vel(other);
						if (ld(s, rest * 16 + 13) > 0.5 && dot(vo, vo) > 0.36) {
							st(s, rest * 16 + 14, 0.0);
							st(s, rest * 16 + 15, 0.0);
						}
					}
					float4 qb  = body_quat(b);
					float  rpb = ld(prop, b * 4 + 2);
					int    skb = int(data[meta + uint(b * 4)]);
					float  r   = rpa + rpb;
					float  r2  = r * r;
					for (int i = 0; i < ska; i += 1) {
						float3 spa = sphere_world(a, i, pa, qa);
						for (int j = 0; j < skb; j += 1) {
							float3 spb = sphere_world(b, j, pb, qb);
							float3 e   = spb - spa;
							float  d2  = dot(e, e);
							if (d2 >= r2 || d2 < 0.000000000001) {
								continue;
							}
							float d = sqrt(d2);
							push_contact(a, b, e / d, (spa + spb) * 0.5, r - d);
						}
					}
				}
			}
		}
	}

	// 3. Chunk vs scene rigid body colliders
	int rb_cnt = int(constant_buffer.counts.w);
	if (rb_cnt > 0) {
		uint rb = slot(S_RB);
		for (int ri = 0; ri < rb_cnt; ri += 1) {
			int    bo    = ri * 20;
			float3 bpos  = float3(ld(rb, bo + 0), ld(rb, bo + 1), ld(rb, bo + 2));
			float  btype = ld(rb, bo + 3);
			float3 bhalf = float3(ld(rb, bo + 4), ld(rb, bo + 5), ld(rb, bo + 6));
			float  brad  = bhalf.x;
			if (btype >= 0.5) {
				brad = length(bhalf);
			}
			float3 rdp = pa - bpos;
			float  rrr = rada + brad;
			if (dot(rdp, rdp) > rrr * rrr) {
				continue;
			}
			if (!da && ld(s, a * 16 + 13) > 0.5) {
				float3 rv = float3(ld(rb, bo + 12), ld(rb, bo + 13), ld(rb, bo + 14));
				if (dot(rv, rv) > 0.25) {
					st(s, a * 16 + 14, 0.0);
					st(s, a * 16 + 15, 0.0);
					da = true;
				}
			}
			if (!da) {
				continue;
			}
			for (int i = 0; i < ska; i += 1) {
				float3 spa = sphere_world(a, i, pa, qa);
				float4 hit = collide_rb(rb, bo, spa, rpa);
				if (hit.x > 0.0) {
					float3 hn = float3(hit.y, hit.z, hit.w);
					float3 pt = spa - hn * rpa;
					push_contact(-(ri + 2), a, hn, pt, hit.x);
				}
			}
		}
	}
}

void accum_body(int b, float3 dv, float3 dw) {
	uint acc = slot(S_ACC);
	uint o   = uint(b * 8);
	uint d0  = atomic_add(data, acc + o + uint(0), to_fixed(dv.x));
	uint d1  = atomic_add(data, acc + o + uint(1), to_fixed(dv.y));
	uint d2  = atomic_add(data, acc + o + uint(2), to_fixed(dv.z));
	uint d3  = atomic_add(data, acc + o + uint(3), to_fixed(dw.x));
	uint d4  = atomic_add(data, acc + o + uint(4), to_fixed(dw.y));
	uint d5  = atomic_add(data, acc + o + uint(5), to_fixed(dw.z));
	uint d6  = atomic_add(data, acc + o + uint(6), uint(1));
}

void k_solve(int ci) {
	uint nc = min(data[slot(S_NC)], constant_buffer.counts.y);
	if (uint(ci) >= nc) {
		return;
	}
	uint   ct     = slot(S_CT);
	int    o      = ci * 16;
	float  af     = ld(ct, o + 0);
	int    a      = int(af - 0.5);
	if (af >= 0.0) {
		a = int(af + 0.5);
	}
	int    b      = int(ld(ct, o + 1) + 0.5);
	float3 n      = float3(ld(ct, o + 2), ld(ct, o + 3), ld(ct, o + 4));
	float3 ra     = float3(ld(ct, o + 5), ld(ct, o + 6), ld(ct, o + 7));
	float3 rb     = float3(ld(ct, o + 8), ld(ct, o + 9), ld(ct, o + 10));
	float  depth  = ld(ct, o + 11);
	float  bounce = ld(ct, o + 12);
	float  jn     = ld(ct, o + 13);
	float  jt     = ld(ct, o + 14);
	float  dt     = constant_buffer.grav.w;

	float mb = inv_mass(b);
	float ib = inv_inertia(b);
	float ma = inv_mass(a);
	float ia = inv_inertia(a);

	float3 v = body_vel(b) + cross(body_angvel(b), rb);
	if (a >= 0) {
		v = v - (body_vel(a) + cross(body_angvel(a), ra));
	}
	else if (a <= -2) {
		uint   rb_off = slot(S_RB);
		int    bo     = (-a - 2) * 20;
		float3 rv     = float3(ld(rb_off, bo + 12), ld(rb_off, bo + 13), ld(rb_off, bo + 14));
		float3 rw     = float3(ld(rb_off, bo + 16), ld(rb_off, bo + 17), ld(rb_off, bo + 18));
		v             = v - (rv + cross(rw, ra));
	}
	float vn     = dot(v, n);
	float target = max(min(0.22 / dt * max(depth - 0.002, 0.0), 1.5), bounce);
	if (depth < 0.0) {
		target = depth / dt;
	}
	float3 cnb    = cross(rb, n);
	float  kn     = mb + ib * dot(cnb, cnb);
	if (a >= 0) {
		float3 cna = cross(ra, n);
		kn += ma + ia * dot(cna, cna);
	}
	if (kn < 0.000000000001) {
		return;
	}
	float dl   = (target - vn) / kn;
	float accn = max(jn + dl, 0.0);
	dl         = accn - jn;
	st(ct, o + 13, accn);
	float3 imp = n * dl;

	// Tangent friction impulse
	float3 vt = v - n * vn;
	float  tl = length(vt);
	if (tl > 0.000001) {
		float3 tdir = vt / tl;
		float3 ctb  = cross(rb, tdir);
		float  kt   = mb + ib * dot(ctb, ctb);
		if (a >= 0) {
			float3 cta = cross(ra, tdir);
			kt += ma + ia * dot(cta, cta);
		}
		if (kt > 0.000000000001) {
			float dt2  = -tl / kt;
			float lim  = constant_buffer.params.y * accn;
			float acct = max(jt + dt2, -lim);
			dt2        = acct - jt;
			st(ct, o + 14, acct);
			imp = imp + tdir * dt2;
		}
	}

	if (mb > 0.0) {
		accum_body(b, imp * mb, cross(rb, imp) * ib);
	}
	if (a >= 0 && ma > 0.0) {
		accum_body(a, -imp * ma, -cross(ra, imp) * ia);
	}
}

void k_apply(int b) {
	uint acc = slot(S_ACC);
	uint o   = uint(b * 8);
	uint cnt = data[acc + o + uint(6)];
	if (cnt == uint(0)) {
		return;
	}
	if (is_dynamic(b)) {
		// Provably stable Jacobi averaging (omega / cnt <= 1 / cnt)
		float inv = 0.72 / max(float(cnt), 1.0) * INV_ACC;
		uint  s   = slot(S_ST);
		st(s, b * 16 + 7, ld(s, b * 16 + 7) + float(int(data[acc + o + uint(0)])) * inv);
		st(s, b * 16 + 8, ld(s, b * 16 + 8) + float(int(data[acc + o + uint(1)])) * inv);
		st(s, b * 16 + 9, ld(s, b * 16 + 9) + float(int(data[acc + o + uint(2)])) * inv);
		st(s, b * 16 + 10, ld(s, b * 16 + 10) + float(int(data[acc + o + uint(3)])) * inv);
		st(s, b * 16 + 11, ld(s, b * 16 + 11) + float(int(data[acc + o + uint(4)])) * inv);
		st(s, b * 16 + 12, ld(s, b * 16 + 12) + float(int(data[acc + o + uint(5)])) * inv);
	}
	for (int k = 0; k < 7; k += 1) {
		data[acc + o + uint(k)] = uint(0);
	}
}

void k_integrate(int b) {
	if (!is_dynamic(b)) {
		return;
	}
	uint   s  = slot(S_ST);
	float  dt = constant_buffer.grav.w;
	float  ldamp = 1.0 / (1.0 + dt * 0.18);
	float  adamp = 1.0 / (1.0 + dt * 1.1);
	float3 v  = body_vel(b) * ldamp;
	float3 w  = body_angvel(b) * adamp;
	float  vl = length(v);
	if (vl > 20.0) {
		v = v * (20.0 / vl);
	}
	float wl = length(w);
	if (wl > 25.0) {
		w = w * (25.0 / wl);
	}
	float3 p  = body_pos(b) + v * dt;
	float4 q  = body_quat(b);
	float  h  = 0.5 * dt;
	float4 dq = float4(w.x * q.w + w.y * q.z - w.z * q.y, w.y * q.w + w.z * q.x - w.x * q.z, w.z * q.w + w.x * q.y - w.y * q.x,
	                   -w.x * q.x - w.y * q.y - w.z * q.z);
	q         = q + dq * h;
	float ql  = length(q);
	if (ql > 0.00000001) {
		q = q / ql;
	}
	else {
		q = float4(0.0, 0.0, 0.0, 1.0);
	}
	uint  acc   = slot(S_ACC);
	bool  touch = data[acc + uint(b * 8 + 7)] != uint(0);
	float still = ld(s, b * 16 + 15);
	float sleep = 0.0;
	if (touch && dot(v, v) < 0.0081 && dot(w, w) < 0.3025) {
		still += 1.0;
		if (still > 10.0) {
			sleep = 1.0;
			v     = float3(0.0, 0.0, 0.0);
			w     = float3(0.0, 0.0, 0.0);
		}
	}
	else {
		still = 0.0;
	}
	st(s, b * 16 + 0, p.x);
	st(s, b * 16 + 1, p.y);
	st(s, b * 16 + 2, p.z);
	st(s, b * 16 + 3, q.x);
	st(s, b * 16 + 4, q.y);
	st(s, b * 16 + 5, q.z);
	st(s, b * 16 + 6, q.w);
	st(s, b * 16 + 7, v.x);
	st(s, b * 16 + 8, v.y);
	st(s, b * 16 + 9, v.z);
	st(s, b * 16 + 10, w.x);
	st(s, b * 16 + 11, w.y);
	st(s, b * 16 + 12, w.z);
	st(s, b * 16 + 14, sleep);
	st(s, b * 16 + 15, still);
}

#[compute, threads(64, 1, 1)]
void fracture() {
	uint3 id = dispatch_thread_id();
	int   t  = int(id.y * constant_buffer.op.z + id.x);
	if (t >= int(constant_buffer.op.y)) {
		return;
	}
	int k = int(constant_buffer.op.x);
	if (k == K_FORCES) {
		k_forces(t);
	}
	else if (k == K_CLEAR) {
		k_clear(t);
	}
	else if (k == K_HASH) {
		k_hash(t);
	}
	else if (k == K_DETECT) {
		k_detect(t);
	}
	else if (k == K_SOLVE) {
		k_solve(t);
	}
	else if (k == K_APPLY) {
		k_apply(t);
	}
	else if (k == K_INTEGRATE) {
		k_integrate(t);
	}
}
