
#ifdef _FULL
#define _ROULETTE
#else
#define _INDIRECT_SKIP_NORMAL
#endif
#define _ENV_SAMPLING

cbuffer constant_buffer {
	float4   eye; // xyz, frame
	float4x4 inv_vp;
	float4   params0; // envstr, envangle, uvscale, env sampling enabled in bit 0 | grain geometries as a bit per geometry above
	float4   params1; // volume geometries as a bit per geometry, volume count, their geometry indices 5 bits each | matid flag in bit 20, dof
	float4   params2; // fog: linear rgb, density (0 = disabled)
	float4   params3; // focus distance (0 = no focus), matid_mask, medium_mask, trans_mask
	float4   params4; // hair_mask, 0, 0, 0
};

bvh     scene;
tex2d   render_target;
tex2d   mytexture0;
tex2d   mytexture1;
tex2d   mytexture2;
tex2d   mytexture_env;
tex2d   mytexture_sobol;
tex2d   mytexture_scramble;
tex2d   mytexture_rank;
tex2d   mytexture_env_cdf;
sampler sampler_linear;

#ifdef _FULL
#ifdef _LOW_SAMPLES
const int SAMPLES = 8;
#else
const int SAMPLES = 64;
#endif
#else
#ifdef _LOW_SAMPLES
const int SAMPLES = 4;
#else
const int SAMPLES = 32;
#endif
#endif

#ifdef _FULL
const int DEPTH = 32;
#else
const int DEPTH = 3; // Opaque hits
#endif

// Sample dimensions: aa.xy, [lens.xy], then per bounce: [roulette], select, [select2], dir.xy, [medium.xyz], light.xy
#ifdef _FULL
const int DIM_LENS   = 2;
const int DIM_BOUNCE = 4;
#else
const int DIM_BOUNCE = 2;
#endif
#ifdef _FULL
const int DIM_RR         = 0;
const int DIM_SELECT     = 1;
const int DIM_SELECT2    = 2;
const int DIM_DIR        = 3;
const int DIM_MEDIUM     = 5; // Free flight, scatter.xy
const int DIM_LIGHT      = 6; // Shares scatter.xy, a medium scatter and a surface light sample never happen in the same bounce
const int DIM_PER_BOUNCE = 8;
#else
const int DIM_LIGHT      = 0;
const int DIM_SELECT     = 2;
const int DIM_DIR        = 3;
const int DIM_PER_BOUNCE = 5;
#endif

#ifdef _ROULETTE
const int   rr_start = 2;
const float rr_max   = 0.5;
const float rr_min   = 0.05;
#endif

const float PI      = 3.1415926535;
const float PI2     = 6.283185307;
const float INV_PI  = 0.31830988618;
const float INV_PI2 = 0.15915494309;
const float INV_256 = 0.00390625;
const float INV_S16 = 0.000030518509476;
#ifdef _ENV_SAMPLING
const float PI_SQ2    = 19.739208802;
const int   ENV_CDF_W = 256;
const int   ENV_CDF_H = 128;
const int   ENV_CDF_N = 32768;
const float INV_CDF_W = 0.00390625;
const float INV_CDF_H = 0.0078125;
#endif

#ifdef _FULL
const int RANK_CACHE_DIMS = 24;
#else
const int RANK_CACHE_DIMS = 16;
#endif

struct tangent_basis {
	float3 tangent;
	float3 binormal;
};

struct sampler_cache {
	uint2 scramble;
	uint4 rank;
#ifdef _FULL
	uint2 rank2;
#endif
};

float2 s16_to_f32(uint val) {
	int a = int(val << 16) >> 16;
	int b = int(val) >> 16;
	return float2(float(a), float(b)) * INV_S16;
}

float3 hit_attribute(float3 a0, float3 a1, float3 a2, float2 barycentrics) {
	return a0 + barycentrics.x * (a1 - a0) + barycentrics.y * (a2 - a0);
}

float2 hit_attribute2d(float2 a0, float2 a1, float2 a2, float2 barycentrics) {
	return a0 + barycentrics.x * (a1 - a0) + barycentrics.y * (a2 - a0);
}

uint2 table_texel(int i) {
	int t = (i & 131071) >> 2;
	return uint2(uint(t & 127), uint(t >> 7));
}

uint table_byte(float4 c, int i) {
	int   ch = i & 3;
	float v  = c.a;
	if (ch == 0) {
		v = c.r;
	}
	else if (ch == 1) {
		v = c.g;
	}
	else if (ch == 2) {
		v = c.b;
	}
	return uint(v * 255.0);
}

uint table_word(float4 c) {
	return uint(c.r * 255.0) | (uint(c.g * 255.0) << 8) | (uint(c.b * 255.0) << 16) | (uint(c.a * 255.0) << 24);
}

uint rank_value_at(int pixel_i, int pixel_j, int sample_dimension, int frame) {
	int    i = (sample_dimension & 255) + (((pixel_i + frame * 9) & 127) + ((pixel_j + frame * 11) & 127) * 128) * 8;
	float4 c = mytexture_rank[table_texel(i)];
	return table_byte(c, i);
}

float rand_indexed(int sample_index, int sample_dimension, uint rank_value, uint scramble_value) {
	sample_index               = sample_index & 255;
	sample_dimension           = sample_dimension & 255;
	int    ranked_sample_index = sample_index ^ int(rank_value);
	float4 sobol               = mytexture_sobol[uint2(uint(ranked_sample_index), uint(sample_dimension))];
	int    value               = int(sobol.r * 255.0);
	value                      = value ^ int(scramble_value);
	return (0.5 + float(value)) * INV_256;
}

float2 equirect(float3 normal, float angle) {
	float phi   = acos(clamp(normal.z, -1.0, 1.0));
	float theta = atan2(-normal.y, normal.x) + PI + angle;
	return float2(theta * INV_PI2, phi * INV_PI);
}

tangent_basis create_basis(float3 normal) {
	float s = 1.0;
	if (normal.z < 0.0) {
		s = -1.0;
	}
	float a = -1.0 / (s + normal.z);
	float b = normal.x * normal.y * a;
	tangent_basis result;
	result.tangent  = float3(1.0 + s * normal.x * normal.x * a, s * b, -s * normal.x);
	result.binormal = float3(b, s + normal.y * normal.y * a, -normal.y);
	return result;
}

float3 camera_ray_direction(float2 screen_pos, float3 eye) {
	float4 world = constant_buffer.inv_vp * float4(screen_pos.x, -screen_pos.y, 0.0, 1.0);
	float3 p     = world.xyz / world.w;
	return normalize(p - eye);
}

float3 surface_albedo(float3 base_color, float metalness) {
	return lerp(base_color, float3(0.0, 0.0, 0.0), metalness);
}

float3 surface_specular(float3 base_color, float metalness) {
	return lerp(float3(0.04, 0.04, 0.04), base_color, metalness);
}

float luma(float3 c) {
	return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 srgb_to_linear(float3 c) {
	return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878);
}

float3 f_schlick(float3 f0, float u) {
	float m  = saturate(1.0 - u);
	float m2 = m * m;
	return f0 + (1.0 - f0) * (m2 * m2 * m);
}

float3 spec_directional_albedo(float3 f0, float ndotv, float roughness) {
	float4 c0   = float4(-1.0, -0.0275, -0.572, 0.022);
	float4 c1   = float4(1.0, 0.0425, 1.04, -0.04);
	float4 r    = c0 * roughness + c1;
	float  a004 = min(r.x * r.x, exp2(-9.28 * ndotv)) * r.x + r.y;
	float2 ab   = float2(-1.04, 1.04) * a004 + r.zw;
	return saturate(f0 * ab.x + ab.y);
}

float smith_lambda(float cos_theta, float alpha2) {
	float c2 = cos_theta * cos_theta;
	return 0.5 * (sqrt(1.0 + alpha2 * (1.0 - c2) / max(c2, 0.0000001)) - 1.0);
}

tangent_basis create_uv_basis_edges(float3 e1, float3 e2, float2 uv0, float2 uv1, float2 uv2, float3 n) {
	float2 d1  = uv1 - uv0;
	float2 d2  = uv2 - uv0;
	float  det = d1.x * d2.y - d2.x * d1.y;
	if (abs(det) > 0.000000000001) {
		float  r  = 1.0 / det;
		float3 tu = (e1 * d2.y - e2 * d1.y) * r;
		float3 tv = (e2 * d1.x - e1 * d2.x) * r;
		float3 t  = tu - n * dot(n, tu);
		float  tl = dot(t, t);
		if (tl > 0.0000000000000001) {
			t        = t * rsqrt(tl);
			float3 b = tv - n * dot(n, tv);
			b        = b - t * dot(t, b);
			float bl = dot(b, b);
			if (bl > 0.0000000000000001) {
				tangent_basis result;
				result.tangent  = t;
				result.binormal = b * rsqrt(bl);
				return result;
			}
		}
	}
	return create_basis(n);
}

#ifdef _GRAINS
// Transforms an object-space normal (covector) to world space using the cofactor (adjugate-transpose)
// of a 3x3 matrix so non-uniformly scaled objects keep exact normals and geometric face orientations.
float3 transform_normal(float3x3 m, float3 n) {
	float3 c0  = m * float3(1.0, 0.0, 0.0);
	float3 c1  = m * float3(0.0, 1.0, 0.0);
	float3 c2  = m * float3(0.0, 0.0, 1.0);
	float3 r0  = cross(c1, c2);
	float3 r1  = cross(c2, c0);
	float3 r2  = cross(c0, c1);
	float  det = dot(c0, r0);
	float3 out = r0 * n.x + r1 * n.y + r2 * n.z;
	if (det < 0.0) {
		out = -out;
	}
	return normalize(out);
}
#endif

float3 cos_weighted_direction(float3 tangent, float3 binormal, float3 n, float u1, float u2) {
	float r   = sqrt(u1);
	float phi = PI2 * u2;
	return tangent * (r * cos(phi)) + binormal * (r * sin(phi)) + n * sqrt(max(0.0, 1.0 - u1));
}

float3 sample_ggx_vndf(float3 ve, float alpha, float u1, float u2) {
	float3 vh    = normalize(float3(alpha * ve.x, alpha * ve.y, ve.z));
	float  lensq = vh.x * vh.x + vh.y * vh.y;
	float3 t1    = float3(1.0, 0.0, 0.0);
	if (lensq > 0.0) {
		t1 = float3(-vh.y, vh.x, 0.0) * rsqrt(lensq);
	}
	float3 t2  = cross(vh, t1);
	float  r   = sqrt(u1);
	float  phi = PI2 * u2;
	float  p1  = r * cos(phi);
	float  p2  = r * sin(phi);
	float  s   = 0.5 * (1.0 + vh.z);
	p2         = (1.0 - s) * sqrt(max(0.0, 1.0 - p1 * p1)) + s * p2;
	float3 nh  = p1 * t1 + p2 * t2 + sqrt(max(0.0, 1.0 - p1 * p1 - p2 * p2)) * vh;
	return normalize(float3(alpha * nh.x, alpha * nh.y, max(0.000001, nh.z)));
}

#ifdef _FULL
float fresnel_dielectric(float cos_i, float eta) {
	float sin2_t = eta * eta * (1.0 - cos_i * cos_i);
	if (sin2_t >= 1.0) {
		return 1.0;
	}
	float cos_t = sqrt(1.0 - sin2_t);
	float rs    = (eta * cos_i - cos_t) / (eta * cos_i + cos_t);
	float rp    = (cos_i - eta * cos_t) / (cos_i + eta * cos_t);
	return 0.5 * (rs * rs + rp * rp);
}

float3 uniform_sphere(float u1, float u2) {
	float z   = 1.0 - 2.0 * u1;
	float r   = sqrt(max(0.0, 1.0 - z * z));
	float phi = PI2 * u2;
	return float3(r * cos(phi), r * sin(phi), z);
}
#endif

#ifdef _SUBSURFACE

float3 refract_dir(float3 i, float3 n, float eta) {
	float c = -dot(i, n);
	float k = 1.0 - eta * eta * (1.0 - c * c);
	if (k < 0.0) {
		return float3(0.0, 0.0, 0.0);
	}
	return i * eta + n * (eta * c - sqrt(k));
}
#endif

float3 offset_ray(float3 p, float3 ng, float3 dir) {
	if (dot(dir, ng) < 0.0) {
		return p - ng * 0.0001;
	}
	return p + ng * 0.0001;
}

sampler_cache init_sampler(uint2 pixel_coord, int frame) {
	int pixel_i = (int(pixel_coord.x) + frame * 9) & 127;
	int pixel_j = (int(pixel_coord.y) + frame * 11) & 127;
	int base    = (pixel_i + pixel_j * 128) * 8;

	sampler_cache cache;
	cache.scramble = uint2(table_word(mytexture_scramble[table_texel(base)]), table_word(mytexture_scramble[table_texel(base + 4)]));
	cache.rank     = uint4(table_word(mytexture_rank[table_texel(base)]), table_word(mytexture_rank[table_texel(base + 4)]),
	                       table_word(mytexture_rank[table_texel(base + 8)]), table_word(mytexture_rank[table_texel(base + 12)]));
#ifdef _FULL
	cache.rank2    = uint2(table_word(mytexture_rank[table_texel(base + 16)]), table_word(mytexture_rank[table_texel(base + 20)]));
#endif
	return cache;
}

float rnd(uint2 pixel_coord, int sample_index, int dim, sampler_cache cache, int frame) {
	int  k             = dim & 7;
	uint scramble_word = cache.scramble.y;
	if (k < 4) {
		scramble_word = cache.scramble.x;
	}
	uint scramble_value = (scramble_word >> ((k & 3) * 8)) & 255;

	uint rank_value;
#ifdef _FULL
	if (dim < RANK_CACHE_DIMS) {
#endif
		int  slot   = dim >> 2;
		uint packed = cache.rank.w;
		if (slot == 0) {
			packed = cache.rank.x;
		}
		else if (slot == 1) {
			packed = cache.rank.y;
		}
		else if (slot == 2) {
			packed = cache.rank.z;
		}
#ifdef _FULL
		else if (slot == 4) {
			packed = cache.rank2.x;
		}
		else if (slot == 5) {
			packed = cache.rank2.y;
		}
#endif
		rank_value = (packed >> ((dim & 3) * 8)) & 255;
#ifdef _FULL
	}
	else {
		rank_value = rank_value_at(int(pixel_coord.x), int(pixel_coord.y), dim, frame);
	}
#endif
	return rand_indexed(sample_index, dim, rank_value, scramble_value);
}

#ifdef _DOF
float4 lens_focus() {
	float3 fwd = camera_ray_direction(float2(0.0, 0.0), constant_buffer.eye.xyz);
	if (constant_buffer.params1.w == 0.0) {
		return float4(fwd, 0.0);
	}
	return float4(fwd, constant_buffer.params3.x);
}

ray camera_ray(uint2 pixel_coord, uint2 dim, int sample_index, sampler_cache cache, int frame, float4 lens) {
	// AA
	float2 xy = float2(pixel_coord);
	xy.x += rnd(pixel_coord, sample_index, 0, cache, frame);
	xy.y += rnd(pixel_coord, sample_index, 1, cache, frame);

	ray r;
	r.min       = 0.0001;
	r.max       = 100.0;
	r.origin    = constant_buffer.eye.xyz;
	r.direction = camera_ray_direction(xy / float2(dim) * 2.0 - 1.0, constant_buffer.eye.xyz);
	if (lens.w > 0.0) {
		float3        focal = r.origin + r.direction * (lens.w / dot(r.direction, lens.xyz));
		tangent_basis b     = create_basis(lens.xyz);
		float         lr    = lens.w * constant_buffer.params1.w * sqrt(rnd(pixel_coord, sample_index, DIM_LENS, cache, frame));
		float         la    = PI2 * rnd(pixel_coord, sample_index, DIM_LENS + 1, cache, frame);
		r.origin            = r.origin + b.tangent * (lr * cos(la)) + b.binormal * (lr * sin(la));
		r.direction         = normalize(focal - r.origin);
	}
	return r;
}
#endif

ray make_ray(float3 origin, float3 direction, float tmin) {
	ray r;
	r.origin    = origin;
	r.direction = direction;
	r.min       = tmin;
	r.max       = 100.0;
	return r;
}

#ifdef _ROULETTE
// Scale for the throughput of a path that goes on, 0 when it ends
float roulette(float3 throughput, float u) {
	float m = max(max(throughput.r, throughput.g), throughput.b);
	if (m <= 0.0001) {
		return 0.0;
	}
	float p = clamp(m, rr_min, rr_max);
	if (u > p) {
		return 0.0;
	}
	return 1.0 / p;
}
#endif

float3 env_radiance_uv(float2 uv, float env_str) {
	float4 env = sample_lod(mytexture_env, sampler_linear, uv, 0.0);
	return env.rgb * env_str;
}

#ifdef _ENV_SAMPLING
struct env_sample {
	float3 dir;
	float  pdf;
	float2 uv;
};

int clamp_int(int x, int low, int high) {
	if (x < low) {
		return low;
	}
	if (x > high) {
		return high;
	}
	return x;
}

// Direction, pdf, and equirectangular uv
env_sample sample_env(float u1, float u2, float env_angle) {
	float  fi = u1 * float(ENV_CDF_N);
	int    i  = clamp_int(int(fi), 0, ENV_CDF_N - 1);
	float  ju = fi - float(i);
	float4 a  = mytexture_env_cdf[uint2(uint(i & 255), uint(i >> 8))];

	int   cell;
	float jv = 0.0;
	float pdf_uv;
	if (u2 < a.x) {
		cell = i;
		if (a.x > 0.0) {
			jv = u2 / a.x;
		}
		pdf_uv = a.z;
	}
	else {
		cell = clamp_int(int(a.y), 0, ENV_CDF_N - 1);
		if (a.x < 1.0) {
			jv = (u2 - a.x) / (1.0 - a.x);
		}
		pdf_uv = a.w;
	}

	float2 uv      = float2((float(cell & 255) + ju) * INV_CDF_W, (float(cell >> 8) + jv) * INV_CDF_H);
	float  phi     = uv.y * PI;
	float  sin_phi = sin(phi);
	float  pdf     = 0.0;
	if (sin_phi > 0.000001) {
		pdf = pdf_uv / (PI_SQ2 * sin_phi);
	}
	float      ang = uv.x * PI2 - PI - env_angle;
	env_sample res;
	res.dir = float3(sin_phi * cos(ang), -sin_phi * sin(ang), cos(phi));
	res.pdf = pdf;
	res.uv  = uv;
	return res;
}

bool env_sampling() {
	return (int(constant_buffer.params0.w) & 1) != 0;
}

float env_pdf_uv(float2 uv, float dir_z) {
	int    x       = clamp_int(int(frac(uv.x) * float(ENV_CDF_W)), 0, ENV_CDF_W - 1);
	int    y       = clamp_int(int(uv.y * float(ENV_CDF_H)), 0, ENV_CDF_H - 1);
	float4 cdf     = mytexture_env_cdf[uint2(uint(x), uint(y))];
	float  sin_phi = sqrt(max(0.0, 1.0 - dir_z * dir_z));
	if (sin_phi > 0.000001) {
		return cdf.z / (PI_SQ2 * sin_phi);
	}
	return 0.0;
}

uint hash_u32(uint x) {
	x = (x ^ uint(61)) ^ (x >> uint(16));
	x = x * uint(9);
	x = x ^ (x >> uint(4));
	x = x * uint(668265261);
	x = x ^ (x >> uint(15));
	return x;
}

uint pixel_hash(uint2 pixel_coord, int sample_index, int dim) {
	return hash_u32(pixel_coord.x ^ hash_u32(pixel_coord.y ^ hash_u32(uint(sample_index) ^ hash_u32(uint(dim)))));
}

float hash_unorm(uint h) {
	return float(h >> uint(8)) * 0.000000059604644775390625;
}

// Warp-coherent (8x4 thread tile) uniform random in [0, 1) for unbiased Russian Roulette.
// Sharing the RR threshold across a 32-lane warp preserves E[1[u < p]/p] = 1 identically per pixel
// while letting all lanes in a warp terminate deep bounces together instead of stalling on 1-2 tail lanes.
float warp_rr_u(uint2 px, int sample_index, int dim, int frame) {
	uint h = hash_u32((px.x >> uint(3)) ^ hash_u32((px.y >> uint(2)) ^ hash_u32(uint(sample_index) ^ hash_u32(uint(dim) ^ hash_u32(uint(frame) * uint(747796405))))));
	return hash_unorm(h);
}

float shadow_rr_scale(float3 contrib, int scatters, float u) {
	float c_max = max(max(contrib.r, contrib.g), contrib.b);
	if (c_max <= 0.0) {
		return 0.0;
	}
#ifdef _FULL
	float thr = 0.04;
	if (scatters == 1) {
		thr = 0.25;
	}
	else if (scatters >= 2) {
		thr = 0.50;
	}
#else
	if (scatters == 0) {
		return 1.0;
	}
	float thr = 0.04;
	if (scatters >= 2) {
		thr = 0.12;
	}
#endif
	if (c_max >= thr) {
		return 1.0;
	}
	float p = clamp(c_max / thr, 0.05, 1.0);
	if (u > p) {
		return 0.0;
	}
	return 1.0 / p;
}

env_sample sample_env_rng(uint2 pixel_coord, int sample_index, int dim, sampler_cache cache, int frame, float env_angle) {
	uint  h  = pixel_hash(pixel_coord, sample_index, dim);
	float j1 = float((h >> uint(8)) & uint(4095)) * 0.000244140625;
	float j2 = float((h >> uint(20)) & uint(4095)) * 0.000244140625;
	float u1 = rnd(pixel_coord, sample_index, dim, cache, frame) + (j1 - 0.5) * INV_256;
	float u2 = rnd(pixel_coord, sample_index, dim + 1, cache, frame) + (j2 - 0.5) * INV_256;
	return sample_env(u1, u2, env_angle);
}

float mis_weight(float pdf_a, float pdf_b) {
	float a = pdf_a * pdf_a;
	float b = pdf_b * pdf_b;
	return a / max(a + b, 0.000000001);
}

// Cosine weighted bsdf and pdf (reusing precomputed alpha2 and lambda_v)
float4 bsdf_eval(float3 wi, float3 n, float3 wo, float ndotv, float3 diffuse_weight, float3 f0, float alpha2, float lambda_v, float specular_chance) {
	float ndotl = dot(n, wi);
	if (ndotl <= 0.0) {
		return float4(0.0, 0.0, 0.0, 0.0);
	}

	float3 h        = normalize(wo + wi);
	float  ndoth    = max(dot(n, h), 0.0);
	float  vdoth    = max(dot(wo, h), 0.0);
	float  den      = ndoth * ndoth * (alpha2 - 1.0) + 1.0;
	float  d        = alpha2 / max(PI * den * den, 0.000000001);
	float  lambda_l = smith_lambda(ndotl, alpha2);
	float3 fresnel  = f_schlick(f0, vdoth);

	float3 spec = fresnel * (d / ((1.0 + lambda_v + lambda_l) * max(4.0 * ndotv * ndotl, 0.000000001)));
	float3 diff = diffuse_weight * INV_PI;

	float pdf_spec = d / ((1.0 + lambda_v) * max(4.0 * ndotv, 0.000000001));
	float pdf_diff = ndotl * INV_PI;

	return float4((diff + spec) * ndotl, specular_chance * pdf_spec + (1.0 - specular_chance) * pdf_diff);
}

float bsdf_pdf_from_ndoth(float ndoth, float ndotl, float ndotv, float alpha2, float lambda_v, float specular_chance) {
	float den      = ndoth * ndoth * (alpha2 - 1.0) + 1.0;
	float d        = alpha2 / max(PI * den * den, 0.000000001);
	float pdf_spec = d / ((1.0 + lambda_v) * max(4.0 * ndotv, 0.000000001));
	float pdf_diff = ndotl * INV_PI;
	return specular_chance * pdf_spec + (1.0 - specular_chance) * pdf_diff;
}

bool occluded(float3 origin, float3 dir) {
	ray shadow_ray;
	shadow_ray.origin    = origin;
	shadow_ray.direction = dir;
	shadow_ray.min       = 0.0001;
	shadow_ray.max       = 100.0;
	ray_query q;
	ray_query_trace_any(q, scene, shadow_ray);
	return ray_query_hit(q);
}
#endif

bool geom_in_mask(uint g, uint mask) {
	if (g >= uint(22)) {
		return ((mask >> uint(22)) & uint(1)) != uint(0);
	}
	return ((mask >> g) & uint(1)) != uint(0);
}

#ifdef _HAIR
// Compact Chiang/Marschner Hair BSDF (R + TT + TRT) for the full path tracer
float hair_Mp(float cos_ti, float cos_to, float sin_ti, float sin_to, float iv, float mn) {
	float a = cos_ti * cos_to * iv;
	return exp(a - sin_ti * sin_to * iv - iv) * rsqrt(1.0 + PI2 * a * a / (a + 0.5)) * mn;
}

float hair_sample_sin_ti(float cos_to, float sin_to, float v, float e2, float u1, float u2) {
	float ct = 1.0 + v * log(lerp(e2, 1.0, max(u1, 0.00001)));
	return clamp(-ct * sin_to + sqrt(max(0.0, 1.0 - ct * ct)) * cos(PI2 * u2) * cos_to, -0.9999, 0.9999);
}

float hair_tlog(float x, float inv_s, float norm) {
	float e = exp(-abs(x) * inv_s);
	return e * norm / ((1.0 + e) * (1.0 + e));
}

float hair_sample_tlog(float u, float s, float k) {
	float a = k / (1.0 + k);
	float c = clamp(lerp(a, 1.0 - a, u), 0.00001, 0.99999);
	return clamp(-s * log(1.0 / c - 1.0), -PI, PI);
}

// Evaluates 3-lobe Marschner hair BSDF from longitudinal (st, ct) and azimuthal |phi| (xyz = f_cos, w = mixture pdf)
float4 hair_eval_ang(float3 a_r, float3 a_tt, float3 a_trt, float3 w_p, float3 iv, float3 mn, float2 its, float2 tn, float4 cs0, float2 cs2, float st, float ct, float pa) {
	float lr  = hair_Mp(ct, cs0.x, st, cs0.y, iv.x, mn.x) * (0.25 * cos(pa * 0.5));
	float ltt = hair_Mp(ct, cs0.z, st, cs0.w, iv.y, mn.y) * hair_tlog(PI - pa, its.x, tn.x);
	float ltr = hair_Mp(ct, cs2.x, st, cs2.y, iv.z, mn.z) * hair_tlog(pa, its.y, tn.y);
	return float4(a_r * lr + a_tt * ltt + a_trt * ltr, w_p.x * lr + w_p.y * ltt + w_p.z * ltr);
}
#endif

#ifdef _SUBSURFACE
float3 sample_geom_tex1_rgb(uint g, float2 ftc, uint2 size1) {
	if (size1.x <= uint(1) || size1.y <= uint(1)) {
		return geometry_texture1(g, uint2(uint(0), uint(0))).rgb;
	}
	float2 fp  = frac(ftc) * float2(size1) - float2(0.5, 0.5);
	int2   i0  = int2(floor(fp));
	float2 ff  = frac(fp);
	uint2  mx  = size1 - uint2(uint(1), uint(1));
	uint2  c00 = uint2(uint(clamp(i0.x, 0, int(mx.x))), uint(clamp(i0.y, 0, int(mx.y))));
	uint2  c10 = uint2(uint(clamp(i0.x + 1, 0, int(mx.x))), c00.y);
	uint2  c01 = uint2(c00.x, uint(clamp(i0.y + 1, 0, int(mx.y))));
	uint2  c11 = uint2(c10.x, c01.y);
	float3 n00 = geometry_texture1(g, c00).rgb;
	float3 n10 = geometry_texture1(g, c10).rgb;
	float3 n01 = geometry_texture1(g, c01).rgb;
	float3 n11 = geometry_texture1(g, c11).rgb;
	return lerp(lerp(n00, n10, ff.x), lerp(n01, n11, ff.x), ff.y);
}

// Continuous surface foam factor for dielectric/ocean media: engages only when IOR drops toward 1.0
// (low metallic) and clarity drops (low occlusion), keeping standard glass/water/wax dielectrics untouched.
float medium_foam_alpha(float4 t2) {
	float m_fac = smoothstep(0.28, 0.02, t2.b);
	float c_fac = smoothstep(0.72, 0.06, t2.r);
	return m_fac * c_fac;
}

float caustic_hash21(float2 p) {
	float3 p3 = frac(float3(p.x, p.y, p.x) * 0.1031);
	p3        = p3 + dot(p3, float3(p3.y, p3.z, p3.x) + 33.33);
	return frac((p3.x + p3.y) * p3.z);
}

float2 caustic_hash22(float2 p) {
	return float2(caustic_hash21(p), caustic_hash21(p + float2(127.1, 311.7)));
}

// Voronoi edge distance (f2 - f1) modeling optical caustic cusp ridges & triple-junction hotspots
float caustic_voronoi_edge(float2 p) {
	float2 n   = floor(p);
	float2 f   = frac(p);
	float  md1 = 8.0;
	float  md2 = 8.0;
	for (int j = -1; j <= 1; j += 1) {
		for (int i = -1; i <= 1; i += 1) {
			float2 g = float2(float(i), float(j));
			float2 o = caustic_hash22(n + g) * 0.82 + float2(0.09, 0.09);
			float2 r = g + o - f;
			float  d = dot(r, r);
			if (d < md1) {
				md2 = md1;
				md1 = d;
			}
			else if (d < md2) {
				md2 = d;
			}
		}
	}
	return sqrt(md2) - sqrt(md1);
}

#ifdef _ENV_SAMPLING
// Evaluates refractive direct sunlight transmission + wave-focused caustics through a medium surface
// (e.g. shallow tropical ocean over sand) while dense shoreline foam casts realistic soft shadows.
float3 medium_light_transmission(float3 origin, float3 wl, float3 log2_med_col, float med_sigma, float uv_scale, bool in_med, uint medium_mask, bool do_caustics) {
	ray sr;
	sr.origin    = origin;
	sr.direction = wl;
	sr.min       = 0.0001;
	sr.max       = 100.0;
	ray_query sq;
	ray_query_trace(sq, scene, sr);
	if (!ray_query_hit(sq)) {
		return float3(1.0, 1.0, 1.0);
	}
	uint wg = ray_query_geometry(sq);
	if (!geom_in_mask(wg, medium_mask)) {
		return float3(0.0, 0.0, 0.0);
	}
	float  t_w    = ray_query_distance(sq);
	float2 wbary  = ray_query_barycentrics(sq);
	uint4  wa0    = ray_query_vertex(sq, 0);
	uint4  wa1    = ray_query_vertex(sq, 1);
	uint4  wa2    = ray_query_vertex(sq, 2);
	float2 wuv0   = s16_to_f32(wa0.w);
	float2 wuv1   = s16_to_f32(wa1.w);
	float2 wuv2   = s16_to_f32(wa2.w);
	float2 wftc   = frac(hit_attribute2d(wuv0, wuv1, wuv2, wbary) * uv_scale);
	uint2  wsize1 = geometry_texture1_size(wg);
	float4 wtex1  = geometry_texture1(wg, uint2(wftc * float2(wsize1)));
	int    wmatid = int(wtex1.a * 255.0 + 0.5) % 3;
	if (wmatid != 2) {
		return float3(0.0, 0.0, 0.0);
	}
	float3 whit = origin + wl * t_w;
	if (occluded(whit + wl * 0.002, wl)) {
		return float3(0.0, 0.0, 0.0);
	}
	uint2  wsize2 = geometry_texture2_size(wg);
	float4 wtex2  = geometry_texture2(wg, uint2(wftc * float2(wsize2)));
	float  wfoam  = medium_foam_alpha(wtex2);
	// Seafoam is dense yet translucent bubbly froth: casts a soft warm shadow on shallow sand & inside bubble holes
	// without turning tiny popped bubble craters dark teal.
	float  foam_pass = lerp(1.0, 0.24, wfoam);

	float  wior    = 1.0 + wtex2.b;
	float  cos_w   = max(abs(wl.z), 0.15);
	float  fres_tr = 1.0;
	if (wior > 1.005) {
		fres_tr = 1.0 - fresnel_dielectric(cos_w, 1.0 / wior);
	}
	if (!in_med) {
		float tr = fres_tr * lerp(1.0, 0.12, wfoam);
		return float3(tr, tr, tr);
	}
	float3 beer   = exp2(log2_med_col * (t_w * 0.85));
	float  vol_tr = exp(-med_sigma * t_w * 0.20);

	float3 caustic_rgb = float3(1.0, 1.0, 1.0);
	if (do_caustics && wsize1.x > uint(1) && wsize1.y > uint(1) && wior > 1.05 && t_w > 0.020 && wtex2.g < 0.32) {
		// Reuse already-fetched wtex1 water normal to drive optical refraction deflection & caustic grouping
		float3 wtn    = normalize(wtex1.rgb * 2.0 - 1.0);
		float2 wslope = float2(wtn.x, wtn.y) / max(wtn.z, 0.25);
		float  refr   = (1.0 - 1.0 / wior) * (1.45 + min(t_w, 1.35) * 3.2);
		float2 warp   = float2(sin(whit.y * 2.4 + whit.x * 1.1 + wslope.x * 3.2), cos(whit.x * 2.2 - whit.y * 1.3 - wslope.y * 3.2)) * 0.28 +
		                float2(cos(whit.x * 4.5 + whit.y * 2.8 + wslope.y * 2.5), sin(whit.y * 4.2 - whit.x * 3.1 + wslope.x * 2.5)) * 0.14;

		// Primary sweeping sunlit caustic web + secondary rotated capillary caustic filigree
		float2 p1   = whit.xy * 2.15 + wslope * refr + warp;
		float2 p2   = float2(whit.x * 0.79 - whit.y * 0.61, whit.x * 0.61 + whit.y * 0.79) * 3.55 - wslope * (refr * 0.90) + float2(11.3, 7.7) - warp * 0.85;
		float  rib1 = 0.0;
		float  rib2 = 0.0;
		for (int ci = 0; ci < 2; ci += 1) {
			float2 cp = p1;
			if (ci == 1) {
				cp = p2;
			}
			float ce = caustic_voronoi_edge(cp);
			if (ci == 0) {
				rib1 = exp(-ce * 13.5);
			}
			else {
				rib2 = exp(-ce * 16.0);
			}
		}
		float  web  = rib1 * 0.68 + rib2 * 0.36 + rib1 * rib2 * 1.95;

		float grp      = 0.55 + 0.75 * smoothstep(0.02, 0.24, length(wslope));
		float c_raw    = clamp(0.36 + web * 3.35 * grp, 0.34, 6.8);
		float smooth_w = (1.0 - smoothstep(0.06, 0.32, wtex2.g)) * smoothstep(0.020, 0.14, t_w);
		float c_val    = lerp(1.0, c_raw, smooth_w);

		// Bright caustic intersections gleam crisp sunlit white-cyan over rich tropical turquoise-blue water
		float peak  = smoothstep(1.30, 3.4, c_val);
		caustic_rgb = float3(c_val * (1.0 + peak * 0.42), c_val * (1.0 + peak * 0.24), c_val * (1.0 + peak * 0.16));
		beer        = lerp(beer, max(beer, float3(0.62, 0.95, 0.99)), peak * 0.72);
	}
	return beer * caustic_rgb * (vol_tr * fres_tr * foam_pass);
}
#endif
#endif

#ifdef _GRAINS
const float GRAIN_CELL   = 0.004; // Grain spacing in world units
const float GRAIN_TOP    = 0.002; // Highest grain point above the plane, half a cell
const int   GRAIN_STEPS  = 64;    // Half cells walked before a ray is lost in the packing
// Fast grain
const int GRAIN_BOUNCES = 3; // Grains a path scatters off, the last one only gathers direct light
//
const float GRAIN_BOTTOM = 0.04;  // Rays this far below the plane are lost

struct grain_hit {
	float3 pos;
	float3 nor;
	uint   id;
	int    state; // 0 lost, 1 grain hit, 2 left the packing, above the plane or at the limit
};

uint grain_hash(float3 cell) {
	return hash_u32(uint(int(cell.x)) ^ hash_u32(uint(int(cell.y)) ^ hash_u32(uint(int(cell.z)) ^ uint(1013904223))));
}

// Distance to the grain of a cell along the ray, -1 on miss; normal in xyz
float4 grain_intersect(float3 cell, float3 o, float3 d, float3 p0, float3 pn) {
	// Two hashes sliced into the grain's random values, 10 bits for the center, 8 for the rest
	uint   h      = grain_hash(cell);
	float3 jitter = float3(float(h & uint(1023)), float((h >> uint(10)) & uint(1023)), float((h >> uint(20)) & uint(1023)));
	float3 center = (cell + (jitter + 0.5) / 1024.0) * GRAIN_CELL;
	if (dot(center - p0, pn) > 0.0) {
		return float4(0.0, 0.0, 0.0, -1.0);
	}
	uint  h1     = hash_u32(h);
	float radius = GRAIN_CELL * (0.38 + 0.12 * float(h1 & uint(255)) / 255.0);

	// Bounding sphere first, most candidates miss
	float3 oc = o - center;
	float  bs = dot(oc, d);
	float  cs = dot(oc, oc) - radius * radius;
	if (bs * bs - dot(d, d) * cs < 0.0 || (cs > 0.0 && bs > 0.0)) {
		return float4(0.0, 0.0, 0.0, -1.0);
	}

	// Squashed along a random axis: x + k (x.a) a maps the ellipsoid to a sphere of the radius
	float  az   = float((h1 >> uint(8)) & uint(255)) / 127.5 - 1.0;
	float  aphi = PI2 * float((h1 >> uint(16)) & uint(255)) / 256.0;
	float  ar   = sqrt(max(0.0, 1.0 - az * az));
	float3 axis = float3(ar * cos(aphi), ar * sin(aphi), az);
	float  k    = 1.0 / (0.55 + 0.45 * float(h1 >> uint(24)) / 255.0) - 1.0;

	float3 os   = oc + axis * (k * dot(oc, axis));
	float3 ds   = d + axis * (k * dot(d, axis));
	float  a    = dot(ds, ds);
	float  b    = dot(os, ds);
	float  c    = dot(os, os) - radius * radius;
	float  disc = b * b - a * c;
	if (disc < 0.0) {
		return float4(0.0, 0.0, 0.0, -1.0);
	}
	float t = (-b - sqrt(disc)) / a;
	if (t < 0.0) {
		return float4(0.0, 0.0, 0.0, -1.0);
	}
	float3 ps = os + ds * t;
	float3 nr = normalize(ps + axis * (k * dot(ps, axis)));
	return float4(nr, t);
}

grain_hit trace_grains(float3 o, float3 d, float3 p0, float3 pn, bool any, float t_limit) {
	float  hc   = GRAIN_CELL * 0.5;
	float3 half = floor(o / hc);
	float3 stp  = step(float3(0.0, 0.0, 0.0), d) * 2.0 - 1.0;
	float3 ad     = max(abs(d), float3(0.0000001, 0.0000001, 0.0000001));
	float3 tdelta = float3(hc, hc, hc) / ad;
	float3 bound  = (half + max(stp, float3(0.0, 0.0, 0.0))) * hc;
	float3 tmax   = (bound - o) * stp / ad;
	float  rise   = dot(d, pn);

	grain_hit result;
	result.pos   = o;
	result.nor   = pn;
	result.id    = uint(0);
	result.state = 0;

	// Nearest hit among the candidates, kept while the next half cells share them: every other step on an axis does
	float3 last_lo = float3(0.5, 0.5, 0.5); // No lattice cell
	float  near_t  = 1000000.0;
	float3 near_n  = pn;
	float3 near_c  = float3(0.0, 0.0, 0.0);

	float t_enter = 0.0;
	for (int s = 0; s < GRAIN_STEPS; s += 1) {
		float t_exit = min(min(tmax.x, tmax.y), tmax.z);

		// Cells whose grain can reach into this half cell
		float3 full = floor(half * 0.5);
		float3 lo   = full - float3(1.0, 1.0, 1.0) + (half - full * 2.0);
		if (lo.x != last_lo.x || lo.y != last_lo.y || lo.z != last_lo.z) {
			last_lo = lo;
			near_t  = 1000000.0;
			for (int k = 0; k < 8; k += 1) {
				float3 cell = lo + float3(float(k & 1), float((k >> 1) & 1), float((k >> 2) & 1));
				float4 g    = grain_intersect(cell, o, d, p0, pn);
				if (g.w >= 0.0) {
					if (any && g.w <= t_limit) {
						result.state = 1;
						return result;
					}
					if (g.w >= t_enter - 0.000001 && g.w < near_t) {
						near_t = g.w;
						near_n = g.xyz;
						near_c = cell;
					}
				}
			}
		}
		if (near_t <= min(t_exit, t_limit) + 0.000001) {
			result.pos   = o + d * near_t;
			result.nor   = near_n;
			result.id    = grain_hash(near_c);
			result.state = 1;
			return result;
		}

		if (t_exit >= t_limit) {
			result.pos   = o + d * t_limit;
			result.state = 2;
			return result;
		}

		float3 p = o + d * t_exit;
		float  h = dot(p - p0, pn);
		if (rise > 0.0 && h > GRAIN_TOP) {
			result.pos   = p;
			result.state = 2;
			return result;
		}
		if (h + GRAIN_BOTTOM < 0.0) {
			return result;
		}

		if (tmax.x < tmax.y && tmax.x < tmax.z) {
			half.x += stp.x;
			tmax.x += tdelta.x;
		}
		else if (tmax.y < tmax.z) {
			half.y += stp.y;
			tmax.y += tdelta.y;
		}
		else {
			half.z += stp.z;
			tmax.z += tdelta.z;
		}
		t_enter = t_exit;
	}

	// Skimming along the surface, out in the open
	float3 p = o + d * t_enter;
	if (dot(p - p0, pn) > 0.0) {
		result.pos   = p;
		result.state = 2;
	}
	return result;
}

// Whether the ray crosses the hit triangle from inside, the geometric normal facing the way of the vertex normals
bool leaving_mesh(uint4 a0, uint4 a1, uint4 a2, float2 barycentrics, float3x3 obj_to_world, float3 dir) {
	float2 zw0 = s16_to_f32(a0.y);
	float2 zw1 = s16_to_f32(a1.y);
	float2 zw2 = s16_to_f32(a2.y);
	float3 vp0 = float3(s16_to_f32(a0.x), zw0.x);
	float3 vp1 = float3(s16_to_f32(a1.x), zw1.x);
	float3 vp2 = float3(s16_to_f32(a2.x), zw2.x);
	float3 n   = hit_attribute(float3(s16_to_f32(a0.z), zw0.y), float3(s16_to_f32(a1.z), zw1.y), float3(s16_to_f32(a2.z), zw2.y), barycentrics);
	float3 ng  = cross(vp1 - vp0, vp2 - vp0);
	if (dot(ng, n) < 0.0) {
		ng = -ng;
	}
	return dot(transform_normal(obj_to_world, ng), dir) > 0.0;
}

// Nearest texel the material was drawn to: slivers of the projected uvs can miss every texel center
uint2 drawn_texel(uint g, uint2 texel, uint2 size) {
	if (geometry_texture0(g, texel).a > 0.0) {
		return texel;
	}
	for (int ring = 1; ring < 4; ring += 1) {
		for (int y = -ring; y <= ring; y += 1) {
			for (int x = -ring; x <= ring; x += 1) {
				if (abs(x) == ring || abs(y) == ring) {
					int2  c = int2(int(texel.x) + x, int(texel.y) + y);
					uint2 t = uint2(uint(clamp_int(c.x, 0, int(size.x) - 1)), uint(clamp_int(c.y, 0, int(size.y) - 1)));
					if (geometry_texture0(g, t).a > 0.0) {
						return t;
					}
				}
			}
		}
	}
	return texel;
}

bool grain_geometry(uint g) {
	if (g > uint(21)) {
		return false;
	}
	return ((int(constant_buffer.params0.w) >> (int(g) + 1)) & 1) != 0;
}

// Mineral mix around the material color: mostly quartz and feldspar tones, some white, iron stained and dark grains
float3 grain_color(float3 base, uint id) {
	float  u1 = hash_unorm(hash_u32(id + uint(11)));
	float  u2 = hash_unorm(hash_u32(id + uint(12)));
	float  u3 = hash_unorm(hash_u32(id + uint(13)));
	float3 c  = base * (0.7 + 0.6 * u1);
	c         = lerp(c, float3(luma(c), luma(c), luma(c)), 0.3 * u3);
	if (u2 < 0.06) {
		float l = luma(base) * (0.1 + 0.15 * u3);
		c       = float3(l, l, l * 0.95);
	}
	else if (u2 < 0.16) {
		c = lerp(c, float3(0.92, 0.9, 0.86), 0.6);
	}
	else if (u2 < 0.26) {
		c = c * float3(1.12, 0.8, 0.6);
	}
	return saturate(c);
}
#endif

#ifdef _VOLUMES
const int   VOLUME_MAX          = 4;
const int   VOLUME_STEPS        = 320;  // Most samples per segment
const int   VOLUME_ITERS        = 512;  // Samples and skips of empty blocks per segment
const float VOLUME_BLOCK        = 4.0;  // Cells per side of the blocks marked empty in blue, MESH_VOLUME_BLOCK
const float VOLUME_DENSITY      = 3.0;  // Optical depth scale of the gas at full density
const float FIRE_EMISSION_SCALE = 1000.0;
const float FIRE_LEVEL          = 0.025; // Flame threshold where incandescence starts
const float VOLUME_PHASE        = 0.0795775; // Isotropic scattering, 1 / (4 pi)

bool volume_geometry(uint g) {
	if (g > uint(23)) {
		return false;
	}
	return ((int(constant_buffer.params1.x) >> int(g)) & 1) != 0;
}

// Geometry of a volume, its texture 1 holds the record of the volume, a texel per row:
// grid corner xyz, cell size | cells xyz | transmittance per unit of distance rgb, scattering | box around the gas min xyz,
// flame glow per unit of distance | box max xyz, sim time
uint vol_geometry(int v) {
	return (uint(constant_buffer.params1.z) >> uint(v * 5)) & uint(31);
}

float4 vol_record(uint g, int row) {
	return geometry_texture1(g, uint2(uint(row), uint(0)));
}

float get_comp4(float4 v, int idx) {
	if (idx == 0) {
		return v.x;
	}
	if (idx == 1) {
		return v.y;
	}
	if (idx == 2) {
		return v.z;
	}
	return v.w;
}

float4 set_comp4(float4 v, int idx, float val) {
	if (idx == 0) {
		v.x = val;
	}
	else if (idx == 1) {
		v.y = val;
	}
	else if (idx == 2) {
		v.z = val;
	}
	else {
		v.w = val;
	}
	return v;
}

// Physically-based CIE 1931 -> Linear Rec.709 blackbody spectrum for wood/hydrocarbon flames (900K - 2600K)
float3 fire_color(float heat) {
	float h   = saturate(heat);
	float T   = 900.0 + 1700.0 * h;
	float u   = max(0.0, (T - 850.0) / 3650.0);
	float g   = clamp(0.90 * pow(u, 1.08) - 0.17 * u * u, 0.0, 1.0);
	float bu  = max(0.0, (T - 1850.0) / 2650.0);
	float b   = clamp(0.505 * pow(bu, 1.55), 0.0, 1.0);
	float tr  = T / 1950.0;
	float lum = (tr * tr) * (tr * tr) * h;
	return float3(1.0, g, b) * lum;
}

float4 volume_cell(uint g, int i, int j, int k, int nx, int ny, int tiles) {
	uint2 t = uint2(uint((k % tiles) * nx + i), uint((k / tiles) * ny + j));
	return geometry_texture0(g, t);
}

float2 volume_trilinear(uint g, float3 q, int nx, int ny, int nz, int tiles) {
	float fnx = float(nx);
	float fny = float(ny);
	float fnz = float(nz);
	if (q.x <= 0.0 || q.y <= 0.0 || q.z < 0.0 || q.x >= fnx || q.y >= fny || q.z >= fnz) {
		return float2(0.0, 0.0);
	}
	float3 p    = clamp(q - float3(0.5, 0.5, 0.5), float3(0.0, 0.0, 0.0), float3(fnx - 1.001, fny - 1.001, fnz - 1.001));
	int    i0   = int(p.x);
	int    j0   = int(p.y);
	int    k0   = int(p.z);
	int    i1   = min(i0 + 1, nx - 1);
	int    j1   = min(j0 + 1, ny - 1);
	int    k1   = min(k0 + 1, nz - 1);
	float3 f    = p - float3(float(i0), float(j0), float(k0));
	float2 c000 = volume_cell(g, i0, j0, k0, nx, ny, tiles).rg;
	float2 c100 = volume_cell(g, i1, j0, k0, nx, ny, tiles).rg;
	float2 c010 = volume_cell(g, i0, j1, k0, nx, ny, tiles).rg;
	float2 c110 = volume_cell(g, i1, j1, k0, nx, ny, tiles).rg;
	float2 c001 = volume_cell(g, i0, j0, k1, nx, ny, tiles).rg;
	float2 c101 = volume_cell(g, i1, j0, k1, nx, ny, tiles).rg;
	float2 c011 = volume_cell(g, i0, j1, k1, nx, ny, tiles).rg;
	float2 c111 = volume_cell(g, i1, j1, k1, nx, ny, tiles).rg;
	float2 c00  = lerp(c000, c100, f.x);
	float2 c10  = lerp(c010, c110, f.x);
	float2 c01  = lerp(c001, c101, f.x);
	float2 c11  = lerp(c011, c111, f.x);
	float2 val  = lerp(lerp(c00, c10, f.y), lerp(c01, c11, f.y), f.z);
	// Soft fade over outermost cells at open domain walls (keep z=0 floor intact)
	float ef = smoothstep(0.0, 1.5, q.x) * smoothstep(0.0, 1.5, fnx - q.x) * smoothstep(0.0, 1.5, q.y) * smoothstep(0.0, 1.5, fny - q.y) *
	           smoothstep(0.0, 1.5, fnz - q.z);
	return val * ef;
}

float vol_hash3(int3 p) {
	uint h = hash_u32(uint(p.x * 374761393 + p.y * 668265263 + p.z * 1274126177));
	return hash_unorm(h);
}

float vol_noise3(float3 p) {
	float3 fl   = floor(p);
	int3   i    = int3(int(fl.x), int(fl.y), int(fl.z));
	float3 f    = p - fl;
	float3 u    = f * f * (float3(3.0, 3.0, 3.0) - f * 2.0);
	float  c000 = vol_hash3(i + int3(0, 0, 0));
	float  c100 = vol_hash3(i + int3(1, 0, 0));
	float  c010 = vol_hash3(i + int3(0, 1, 0));
	float  c110 = vol_hash3(i + int3(1, 1, 0));
	float  c001 = vol_hash3(i + int3(0, 0, 1));
	float  c101 = vol_hash3(i + int3(1, 0, 1));
	float  c011 = vol_hash3(i + int3(0, 1, 1));
	float  c111 = vol_hash3(i + int3(1, 1, 1));
	float  c00  = lerp(c000, c100, u.x);
	float  c10  = lerp(c010, c110, u.x);
	float  c01  = lerp(c001, c101, u.x);
	float  c11  = lerp(c011, c111, u.x);
	return lerp(lerp(c00, c10, u.y), lerp(c01, c11, u.y), u.z);
}

// Smooth trilinear smoke density with sub-voxel billowing turbulence on fine rays
float volume_sample_smoke(uint g, float3 q, int nx, int ny, int nz, int tiles, float sim_time, bool fine) {
	float dens = volume_trilinear(g, q, nx, ny, nz, tiles).y;
	if (!fine || dens <= 0.001) {
		return dens;
	}
	float3 np   = float3(q.x * 0.28, q.y * 0.28, q.z * 0.28 - sim_time * 0.35);
	float  wx   = vol_noise3(np + float3(3.1, 7.4, 1.9)) - 0.5;
	float  wy   = vol_noise3(np + float3(11.7, 2.3, 9.2)) - 0.5;
	float  wz   = vol_noise3(np + float3(5.8, 13.1, 4.6)) - 0.5;
	float3 np2  = np * 2.15 + float3(17.2, 5.1, 3.8);
	wx          = wx + (vol_noise3(np2) - 0.5) * 0.45;
	wy          = wy + (vol_noise3(np2 + float3(6.4, 21.9, 12.1)) - 0.5) * 0.45;
	wz          = wz + (vol_noise3(np2 + float3(13.1, 4.7, 19.5)) - 0.5) * 0.45;
	float  wamp = 0.85 * smoothstep(0.0, 1.5, q.z);
	float  wd   = volume_trilinear(g, q + float3(wx * wamp, wy * wamp, wz * wamp), nx, ny, nz, tiles).y;
	if (wd > 0.001) {
		float bn = vol_noise3(np * 2.1 + float3(29.3, 11.7, 4.1)) * 0.65 + vol_noise3(np * 4.3 + float3(7.1, 23.9, 15.3)) * 0.35;
		wd       = wd * lerp(0.75, 1.25, bn);
	}
	return wd;
}

// Smooth trilinear fire + smoke with vertically-stretched turbulent flame filaments on fine rays
float2 volume_sample_fire(uint g, float3 q, int nx, int ny, int nz, int tiles, float sim_time, bool fine) {
	float2 raw   = volume_trilinear(g, q, nx, ny, nz, tiles);
	float  flame = raw.x;
	float  dens  = raw.y;
	if (fine && (flame > 0.01 || dens > 0.01)) {
		float3 np   = float3(q.x * 0.24, q.y * 0.24, q.z * 0.10 - sim_time * 3.6);
		float  wx   = vol_noise3(np + float3(3.1, 7.4, 1.9)) - 0.5;
		float  wy   = vol_noise3(np + float3(11.7, 2.3, 9.2)) - 0.5;
		float  wz   = vol_noise3(np + float3(5.8, 13.1, 4.6)) - 0.5;
		float3 np2  = float3(q.x * 0.54, q.y * 0.54, q.z * 0.22 - sim_time * 5.8);
		wx          = wx + (vol_noise3(np2 + float3(17.2, 5.1, 3.8)) - 0.5) * 0.50;
		wy          = wy + (vol_noise3(np2 + float3(6.4, 21.9, 12.1)) - 0.5) * 0.50;
		float  wamp = 2.8 * (0.35 + 0.65 * (1.0 - saturate(flame)));
		float2 fd   = volume_trilinear(g, q + float3(wx * wamp, wy * wamp, wz * wamp * 0.50), nx, ny, nz, tiles);
		flame       = fd.x;
		dens        = fd.y;
		if (flame > FIRE_LEVEL * 0.5) {
			float n1     = vol_noise3(np2 + float3(19.3, 4.7, 0.0));
			float n2     = vol_noise3(float3(q.x * 1.15, q.y * 1.15, q.z * 0.38 - sim_time * 8.0) + float3(27.1, 14.2, 8.3));
			float n3     = vol_noise3(float3(q.x * 2.35, q.y * 2.35, q.z * 0.72 - sim_time * 11.0) + float3(3.7, 31.4, 15.9));
			float r1     = 1.0 - abs(n1 * 2.0 - 1.0);
			float r2     = 1.0 - abs(n2 * 2.0 - 1.0);
			float r3     = 1.0 - abs(n3 * 2.0 - 1.0);
			float streak = r1 * r1 * 0.32 + r2 * r2 * 0.44 + r3 * r3 * 0.24;
			float detail = 0.26 + 1.32 * (n1 * 0.24 + streak * 0.76);
			float edge   = saturate((flame - 0.025) / 0.32);
			flame        = max(0.0, flame * detail - 0.14 * (1.0 - edge) * (1.0 - n1));
		}
		if (dens > 0.01) {
			float sn1 = vol_noise3(np * 1.7 + float3(41.2, 9.5, 0.0));
			float sn2 = vol_noise3(np2 * 1.9 + float3(13.8, 29.1, 0.0));
			float sn  = sn1 * 0.65 + sn2 * 0.35;
			dens      = max(0.0, dens * (0.45 + 0.90 * sn) - 0.05);
		}
	}
	return float2(flame, dens);
}

// Distance to exit an empty 4x4x4 block starting from q_b, or -1 if the block is non-empty
float volume_empty_exit(uint g, float3 q_b, float3 inv_w, float3 toward_block, float inv_block, float cell, int nx, int ny, int nz, int tiles) {
	int    i = clamp_int(int(floor(q_b.x)), 0, nx - 1);
	int    j = clamp_int(int(floor(q_b.y)), 0, ny - 1);
	int    k = clamp_int(int(floor(q_b.z)), 0, nz - 1);
	float4 c = volume_cell(g, i, j, k, nx, ny, tiles);
	if (c.b <= 0.5) {
		return -1.0;
	}
	float3 lo = floor(q_b * inv_block) * VOLUME_BLOCK;
	float3 ex = (lo + toward_block - q_b) * inv_w;
	return max(min(min(ex.x, ex.y), ex.z), 0.0) + cell * 0.01;
}

struct volume_path {
	float3 emission; // Glow reaching the start of the segment
	float3 trans;    // Transmittance up to the end, or to the scattering
	float  t;        // Where it scatters
	int    state;    // 0 passed, 1 scattered, 2 absorbed
};

volume_path volume_march(float3 o, float3 d, float seg, float tau_target, float jitter, float step_cells, uint seed, bool shadow) {
	volume_path res;
	res.emission = float3(0.0, 0.0, 0.0);
	res.trans    = float3(1.0, 1.0, 1.0);
	res.t        = seg;
	res.state    = 0;

	float3 dd = d;
	if (abs(dd.x) < 0.00000001) {
		dd.x = 0.00000001;
	}
	if (abs(dd.y) < 0.00000001) {
		dd.y = 0.00000001;
	}
	if (abs(dd.z) < 0.00000001) {
		dd.z = 0.00000001;
	}
	float3 inv          = float3(1.0, 1.0, 1.0) / dd;
	float3 toward       = step(float3(0.0, 0.0, 0.0), dd); // Far side of a block per axis
	float3 toward_block = toward * VOLUME_BLOCK;
	float  inv_block    = 1.0 / VOLUME_BLOCK;
	int    count        = int(constant_buffer.params1.y);

	// Intersect all volumes up front so overlapping volumes can be marched jointly without AABB seams
	float4 v_en      = float4(1000000.0, 1000000.0, 1000000.0, 1000000.0);
	float4 v_le      = float4(-1.0, -1.0, -1.0, -1.0);
	int    hit_count = 0;
	int    first_v   = -1;
	float  t_start   = seg;
	float  t_end     = 0.0;
	float  min_cell  = 1000000.0;
	for (int u = 0; u < count; u += 1) {
		uint   gu  = vol_geometry(u);
		float3 ta  = (vol_record(gu, 3).xyz - o) * inv;
		float3 tb  = (vol_record(gu, 4).xyz - o) * inv;
		float3 tmn = min(ta, tb);
		float3 tmx = max(ta, tb);
		float  en  = max(max(tmn.x, tmn.y), max(tmn.z, 0.0));
		float  le  = min(min(tmx.x, tmx.y), min(tmx.z, seg));
		if (en < le) {
			v_en      = set_comp4(v_en, u, en);
			v_le      = set_comp4(v_le, u, le);
			hit_count = hit_count + 1;
			if (first_v < 0) {
				first_v = u;
			}
			t_start  = min(t_start, en);
			t_end    = max(t_end, le);
			min_cell = min(min_cell, vol_record(gu, 0).w);
		}
	}
	if (hit_count == 0) {
		return res;
	}

	bool  fine = !shadow && step_cells <= 1.25;
	float tau  = 0.0;

	// Fast single-volume path
	if (hit_count == 1) {
		uint   g         = vol_geometry(first_v);
		float  enter     = get_comp4(v_en, first_v);
		float  leave     = get_comp4(v_le, first_v);
		float4 grid      = vol_record(g, 0);
		float4 cells     = vol_record(g, 1);
		float4 smoke     = vol_record(g, 2);
		float  glow_unit = vol_record(g, 3).w;
		float  sim_time  = vol_record(g, 4).w;
		int    nx        = int(cells.x);
		int    ny        = int(cells.y);
		int    nz        = int(cells.z);
		int    tiles     = int(geometry_texture0_size(g).x) / nx;
		float3 absorb    = log(max(smoke.xyz, float3(0.001, 0.001, 0.001))) * VOLUME_DENSITY;
		float  scatter   = smoke.w * VOLUME_DENSITY;
		if (shadow) {
			absorb = absorb - scatter;
		}
		float  inv_cell = 1.0 / grid.w;
		float3 q0       = (o - grid.xyz) * inv_cell;
		float3 dq       = d * inv_cell;
		float3 inv_w    = grid.w * inv;
		bool   has_glow = !shadow && glow_unit > 0.0;
		float  fire_ext = 1.6 / max(grid.w * float(min(nx, ny)) * 0.33, 0.05);
		float  od       = 0.0;
		float  ab_max   = min(max(max(absorb.x, absorb.y), absorb.z), 0.0 - 0.000001);
		float  od_limit = log(0.002) / ab_max;

		float dt = grid.w * step_cells;
		if (leave - enter > dt * float(VOLUME_STEPS)) {
			dt = (leave - enter) / float(VOLUME_STEPS);
		}
		float tb = enter;
		for (int s = 0; s < VOLUME_ITERS && tb < leave; s += 1) {
			float3 q_b  = q0 + dq * tb;
			float  skip = volume_empty_exit(g, q_b, inv_w, toward_block, inv_block, grid.w, nx, ny, nz, tiles);
			if (skip >= 0.0) {
				tb = tb + skip;
				continue;
			}
			float  step_h = min(dt, leave - tb);
			float  t      = tb + jitter * step_h;
			float3 q      = q0 + dq * t;
			if (!has_glow) {
				float dens = volume_sample_smoke(g, q, nx, ny, nz, tiles, sim_time, fine);
				if (dens > 0.0) {
					float dh = dens * step_h;
					if (!shadow) {
						float sc_d = scatter * dens;
						if (tau + sc_d * step_h >= tau_target) {
							float part = clamp((tau_target - tau) / max(sc_d, 0.000001), 0.0, step_h);
							float od_f = od + dens * part;
							if (od_f > 0.0) {
								res.trans = res.trans * exp(absorb * od_f);
							}
							res.t     = tb + part;
							res.state = 1;
							return res;
						}
						tau += sc_d * step_h;
					}
					od += dh;
					if (od >= od_limit) {
						res.state = 2;
						return res;
					}
				}
			}
			else {
				float2 fd    = volume_sample_fire(g, q, nx, ny, nz, tiles, sim_time, fine);
				float  flame = fd.x;
				float  dens  = fd.y;
				float3 glow  = float3(0.0, 0.0, 0.0);
				float  f_od  = 0.0;
				if (flame > FIRE_LEVEL) {
					float heat = saturate(pow((flame - FIRE_LEVEL) / (0.94 - FIRE_LEVEL), 0.78));
					glow       = fire_color(heat) * glow_unit;
					f_od       = flame * flame * fire_ext;
				}
				res.emission += res.trans * glow * step_h;
				if (dens > 0.0 || f_od > 0.0) {
					if (dens > 0.0) {
						float sc_d = scatter * dens;
						if (tau + sc_d * step_h >= tau_target) {
							float part = clamp((tau_target - tau) / max(sc_d, 0.000001), 0.0, step_h);
							res.trans  = res.trans * exp(absorb * (dens * part) - float3(f_od * part, f_od * part, f_od * part));
							res.t      = tb + part;
							res.state  = 1;
							return res;
						}
						tau += sc_d * step_h;
					}
					float3 ext = absorb * (dens * step_h) - float3(f_od * step_h, f_od * step_h, f_od * step_h);
					res.trans  = res.trans * exp(ext);
					if (max(max(res.trans.x, res.trans.y), res.trans.z) < 0.002) {
						res.state = 2;
						return res;
					}
				}
			}
			tb += step_h;
		}
		if (!has_glow && od > 0.0) {
			res.trans = res.trans * exp(absorb * od);
		}
		return res;
	}

	// Simultaneous multi-volume march (order-independent mixture for overlapping smoke/fire volumes)
	float dt = min_cell * step_cells;
	if (t_end - t_start > dt * float(VOLUME_STEPS)) {
		dt = (t_end - t_start) / float(VOLUME_STEPS);
	}
	float tb = t_start;
	for (int s = 0; s < VOLUME_ITERS && tb < t_end; s += 1) {
		bool  any_cov   = false;
		bool  all_empty = true;
		float min_skip  = t_end;
		for (int u = 0; u < count; u += 1) {
			float en_u = get_comp4(v_en, u);
			float le_u = get_comp4(v_le, u);
			if (en_u >= le_u) {
				continue;
			}
			if (en_u > tb && en_u < min_skip) {
				min_skip = en_u;
			}
			if (tb >= en_u && tb < le_u) {
				any_cov      = true;
				uint   gu    = vol_geometry(u);
				float4 grid  = vol_record(gu, 0);
				float4 cells = vol_record(gu, 1);
				int    nx    = int(cells.x);
				int    ny    = int(cells.y);
				int    nz    = int(cells.z);
				int    tiles = int(geometry_texture0_size(gu).x) / nx;
				float3 q_b   = (o + d * tb - grid.xyz) / grid.w;
				float  skip  = volume_empty_exit(gu, q_b, grid.w * inv, toward_block, inv_block, grid.w, nx, ny, nz, tiles);
				if (skip >= 0.0) {
					min_skip = min(min_skip, min(tb + skip, le_u));
				}
				else {
					all_empty = false;
				}
			}
		}
		if (!any_cov || all_empty) {
			tb = max(min_skip, tb + min_cell * 0.01);
			continue;
		}
		float  step_h     = min(dt, t_end - tb);
		float  t          = tb + jitter * step_h;
		float  step_sc    = 0.0;
		float3 step_ab    = float3(0.0, 0.0, 0.0);
		float3 step_emit  = float3(0.0, 0.0, 0.0);
		for (int u = 0; u < count; u += 1) {
			float en_u = get_comp4(v_en, u);
			float le_u = get_comp4(v_le, u);
			if (t < en_u || t > le_u) {
				continue;
			}
			uint   gu        = vol_geometry(u);
			float4 grid      = vol_record(gu, 0);
			float4 cells     = vol_record(gu, 1);
			float4 smoke     = vol_record(gu, 2);
			float  glow_unit = vol_record(gu, 3).w;
			float  sim_time  = vol_record(gu, 4).w;
			int    nx        = int(cells.x);
			int    ny        = int(cells.y);
			int    nz        = int(cells.z);
			int    tiles     = int(geometry_texture0_size(gu).x) / nx;
			float3 q         = (o + d * t - grid.xyz) / grid.w;
			float3 absorb    = log(max(smoke.xyz, float3(0.001, 0.001, 0.001))) * VOLUME_DENSITY;
			float  scatter   = smoke.w * VOLUME_DENSITY;
			if (shadow) {
				absorb = absorb - scatter;
			}
			bool has_glow = !shadow && glow_unit > 0.0;
			if (!has_glow) {
				float dens = volume_sample_smoke(gu, q, nx, ny, nz, tiles, sim_time, fine);
				if (dens > 0.0) {
					step_sc = step_sc + scatter * dens;
					step_ab = step_ab + absorb * dens;
				}
			}
			else {
				float2 fd    = volume_sample_fire(gu, q, nx, ny, nz, tiles, sim_time, fine);
				float  flame = fd.x;
				float  dens  = fd.y;
				if (flame > FIRE_LEVEL) {
					float fire_ext = 1.6 / max(grid.w * float(min(nx, ny)) * 0.33, 0.05);
					float heat     = saturate(pow((flame - FIRE_LEVEL) / (0.94 - FIRE_LEVEL), 0.78));
					float f_od     = flame * flame * fire_ext;
					step_emit      = step_emit + fire_color(heat) * glow_unit;
					step_ab        = step_ab - float3(f_od, f_od, f_od);
				}
				if (dens > 0.0) {
					step_sc = step_sc + scatter * dens;
					step_ab = step_ab + absorb * dens;
				}
			}
		}
		res.emission += res.trans * step_emit * step_h;
		if (step_sc > 0.0 || min(min(step_ab.x, step_ab.y), step_ab.z) < 0.0) {
			if (!shadow && step_sc > 0.0 && tau + step_sc * step_h >= tau_target) {
				float part = clamp((tau_target - tau) / max(step_sc, 0.000001), 0.0, step_h);
				res.trans  = res.trans * exp(step_ab * part);
				res.t      = tb + part;
				res.state  = 1;
				return res;
			}
			tau += step_sc * step_h;
			res.trans = res.trans * exp(step_ab * step_h);
			if (max(max(res.trans.x, res.trans.y), res.trans.z) < 0.002) {
				res.state = 2;
				return res;
			}
		}
		tb += step_h;
	}
	return res;
}
#endif

#ifdef _FOG
const float FOG_DENSITY_SCALE  = 0.5;
const float FOG_HEIGHT_FALLOFF = 0.25;
const float FOG_BASE_Z         = 0.0;
const float FOG_MAX_DIST       = 25.0;
const float FOG_ANISOTROPY     = 0.5;

float fog_tau_above(float oz, float dz, float a, float b, float sigma0) {
	float len = b - a;
	if (len <= 0.0) {
		return 0.0;
	}
	float za = oz + a * dz;
	float zb = oz + b * dz;
	float sa = sigma0 * exp(-FOG_HEIGHT_FALLOFF * max(za - FOG_BASE_Z, 0.0));
	float c  = FOG_HEIGHT_FALLOFF * dz;
	if (abs(c) < 0.0001) {
		return sa * len;
	}
	float sb = sigma0 * exp(-FOG_HEIGHT_FALLOFF * max(zb - FOG_BASE_Z, 0.0));
	return max((sa - sb) / c, 0.0);
}

float fog_sample_above(float oz, float dz, float a, float b, float sigma0, float tau_target) {
	float za = oz + a * dz;
	float sa = sigma0 * exp(-FOG_HEIGHT_FALLOFF * max(za - FOG_BASE_Z, 0.0));
	float c  = FOG_HEIGHT_FALLOFF * dz;
	if (abs(c) < 0.0001) {
		return min(a + tau_target / max(sa, 0.0000001), b);
	}
	float st = max(sa - c * tau_target, 0.0000001);
	return clamp(a - log(st / max(sa, 0.0000001)) / c, a, b);
}

float fog_optical_depth(float3 o, float3 d, float seg) {
	float sigma0 = constant_buffer.params2.w * FOG_DENSITY_SCALE;
	float len    = min(seg, FOG_MAX_DIST);
	if (sigma0 <= 0.0 || len <= 0.0) {
		return 0.0;
	}
	float oz = o.z;
	float dz = d.z;
	float z1 = oz + len * dz;
	if (oz <= FOG_BASE_Z && z1 <= FOG_BASE_Z) {
		return sigma0 * len;
	}
	if (oz >= FOG_BASE_Z && z1 >= FOG_BASE_Z) {
		return fog_tau_above(oz, dz, 0.0, len, sigma0);
	}
	float t_plane = clamp((FOG_BASE_Z - oz) / dz, 0.0, len);
	if (oz < FOG_BASE_Z) {
		return sigma0 * t_plane + fog_tau_above(oz, dz, t_plane, len, sigma0);
	}
	return fog_tau_above(oz, dz, 0.0, t_plane, sigma0) + sigma0 * (len - t_plane);
}

float fog_sample_distance(float3 o, float3 d, float seg, float tau_target) {
	float sigma0 = constant_buffer.params2.w * FOG_DENSITY_SCALE;
	float len    = min(seg, FOG_MAX_DIST);
	if (sigma0 <= 0.0 || len <= 0.0) {
		return -1.0;
	}
	float oz = o.z;
	float dz = d.z;
	float z1 = oz + len * dz;
	if (oz <= FOG_BASE_Z && z1 <= FOG_BASE_Z) {
		float t = tau_target / sigma0;
		if (t < len) {
			return t;
		}
		return -1.0;
	}
	if (oz >= FOG_BASE_Z && z1 >= FOG_BASE_Z) {
		if (tau_target < fog_tau_above(oz, dz, 0.0, len, sigma0)) {
			return fog_sample_above(oz, dz, 0.0, len, sigma0, tau_target);
		}
		return -1.0;
	}
	float t_plane = clamp((FOG_BASE_Z - oz) / dz, 0.0, len);
	if (oz < FOG_BASE_Z) {
		float tau0 = sigma0 * t_plane;
		if (tau_target < tau0) {
			return tau_target / sigma0;
		}
		float rem = tau_target - tau0;
		if (rem < fog_tau_above(oz, dz, t_plane, len, sigma0)) {
			return fog_sample_above(oz, dz, t_plane, len, sigma0, rem);
		}
		return -1.0;
	}
	float tau0 = fog_tau_above(oz, dz, 0.0, t_plane, sigma0);
	if (tau_target < tau0) {
		return fog_sample_above(oz, dz, 0.0, t_plane, sigma0, tau_target);
	}
	float rem = tau_target - tau0;
	if (rem < sigma0 * (len - t_plane)) {
		return t_plane + rem / sigma0;
	}
	return -1.0;
}

float hg_phase(float cos_theta, float g) {
	float g2    = g * g;
	float denom = max(1.0 + g2 - 2.0 * g * cos_theta, 0.0001);
	return (1.0 - g2) / (4.0 * PI * denom * sqrt(denom));
}

float3 sample_hg(float3 dir, float g, float u1, float u2) {
	float cos_theta;
	if (abs(g) < 0.001) {
		cos_theta = 1.0 - 2.0 * u1;
	}
	else {
		float s   = (1.0 - g * g) / (1.0 - g + 2.0 * g * u1);
		cos_theta = clamp((1.0 + g * g - s * s) / (2.0 * g), -1.0, 1.0);
	}
	float         sin_theta = sqrt(max(0.0, 1.0 - cos_theta * cos_theta));
	float         phi       = PI2 * u2;
	tangent_basis b         = create_basis(dir);
	return normalize(b.tangent * (sin_theta * cos(phi)) + b.binormal * (sin_theta * sin(phi)) + dir * cos_theta);
}
#endif

#ifdef _ENV_SAMPLING
// Transmittance of gas and fog along an unoccluded shadow ray
float3 gas_transmittance(float3 origin, float3 dir, uint2 px, int sample_index, int seed_dim, bool has_volumes, bool has_fog) {
	float3 tr = float3(1.0, 1.0, 1.0);
#ifdef _VOLUMES
	if (has_volumes) {
		uint        seed   = pixel_hash(px, sample_index, seed_dim);
		float       jitter = hash_unorm(hash_u32(seed ^ uint(1640531527)));
		volume_path vp     = volume_march(origin, dir, 100.0, 1000000.0, jitter, 2.0, seed, true);
		tr                 = vp.trans;
	}
#endif
#ifdef _FOG
	if (has_fog) {
		tr = tr * exp(-fog_optical_depth(origin, dir, FOG_MAX_DIST));
	}
#endif
	return tr;
}
#endif


#ifdef _FULL
uint pack_oct(float3 v) {
	float  inv = 1.0 / max(abs(v.x) + abs(v.y) + abs(v.z), 0.00001);
	float2 p   = v.xy * inv;
	if (v.z < 0.0) {
		float sx = 1.0;
		if (p.x < 0.0) {
			sx = -1.0;
		}
		float sy = 1.0;
		if (p.y < 0.0) {
			sy = -1.0;
		}
		p = float2((1.0 - abs(p.y)) * sx, (1.0 - abs(p.x)) * sy);
	}
	uint ux = uint(clamp(p.x * 0.5 + 0.5, 0.0, 1.0) * 65535.0 + 0.5);
	uint uy = uint(clamp(p.y * 0.5 + 0.5, 0.0, 1.0) * 65535.0 + 0.5);
	return ux | (uy << uint(16));
}

float3 unpack_oct(uint u) {
	float2 p = float2(float(u & uint(65535)), float(u >> uint(16))) * (2.0 / 65535.0) - float2(1.0, 1.0);
	float3 v = float3(p.x, p.y, 1.0 - abs(p.x) - abs(p.y));
	if (v.z < 0.0) {
		float sx = 1.0;
		if (v.x < 0.0) {
			sx = -1.0;
		}
		float sy = 1.0;
		if (v.y < 0.0) {
			sy = -1.0;
		}
		v.x = (1.0 - abs(p.y)) * sx;
		v.y = (1.0 - abs(p.x)) * sy;
	}
	return normalize(v);
}

uint pack_u8x4(float r, float g, float b, float a) {
	uint ur = uint(clamp(r, 0.0, 1.0) * 255.0 + 0.5);
	uint ug = uint(clamp(g, 0.0, 1.0) * 255.0 + 0.5);
	uint ub = uint(clamp(b, 0.0, 1.0) * 255.0 + 0.5);
	uint ua = uint(clamp(a, 0.0, 1.0) * 255.0 + 0.5);
	return ur | (ug << uint(8)) | (ub << uint(16)) | (ua << uint(24));
}
#endif

#ifndef _FULL
struct core_hit {
	bool   hit;
	float3 pos;
	float3 n;
	float3 ng;
	float3 texcolor;
	float  rough;
	float  metal;
};

core_hit core_trace_hit(float3 ro, float3 rd, float uv_scale) {
	core_hit res;
	res.hit      = false;
	res.pos      = float3(0.0, 0.0, 0.0);
	res.n        = float3(0.0, 0.0, 1.0);
	res.ng       = float3(0.0, 0.0, 1.0);
	res.texcolor = float3(0.0, 0.0, 0.0);
	res.rough    = 0.5;
	res.metal    = 0.0;

	ray_query q;
	ray_query_trace(q, scene, make_ray(ro, rd, 0.0001));
	if (!ray_query_hit(q)) {
		return res;
	}
	res.hit             = true;
	float  ray_t        = ray_query_distance(q);
	uint   g            = ray_query_geometry(q);
	float2 barycentrics = ray_query_barycentrics(q);
	uint4  a0           = ray_query_vertex(q, 0);
	uint4  a1           = ray_query_vertex(q, 1);
	uint4  a2           = ray_query_vertex(q, 2);

	float2 vuv = hit_attribute2d(s16_to_f32(a0.w), s16_to_f32(a1.w), s16_to_f32(a2.w), barycentrics);
	float2 ftc = frac(vuv * uv_scale);
	float4 t0  = geometry_texture0(g, uint2(ftc * float2(geometry_texture0_size(g))));
	float4 t2  = geometry_texture2(g, uint2(ftc * float2(geometry_texture2_size(g))));

	res.pos      = ro + rd * ray_t;
	float2 zw0   = s16_to_f32(a0.y);
	float2 zw1   = s16_to_f32(a1.y);
	float2 zw2   = s16_to_f32(a2.y);
	float3 vp0   = float3(s16_to_f32(a0.x), zw0.x);
	float3 ng_o  = cross(float3(s16_to_f32(a1.x), zw1.x) - vp0, float3(s16_to_f32(a2.x), zw2.x) - vp0);
	float3 n_obj = hit_attribute(float3(s16_to_f32(a0.z), zw0.y), float3(s16_to_f32(a1.z), zw1.y), float3(s16_to_f32(a2.z), zw2.y), barycentrics);
	if (dot(ng_o, ng_o) <= 0.00000000000000000001) {
		ng_o = n_obj;
	}
	if (dot(ng_o, n_obj) < 0.0) {
		ng_o = -ng_o;
	}
	float3x3 o2w  = ray_query_object_to_world(q);
	float3   mc0  = o2w * float3(1.0, 0.0, 0.0);
	float3   mc1  = o2w * float3(0.0, 1.0, 0.0);
	float3   mc2  = o2w * float3(0.0, 0.0, 1.0);
	float3   mr0  = cross(mc1, mc2);
	float3   mr1  = cross(mc2, mc0);
	float3   mr2  = cross(mc0, mc1);
	float    mdet = dot(mc0, mr0);
	float3   no   = mr0 * n_obj.x + mr1 * n_obj.y + mr2 * n_obj.z;
	float3   ngo  = mr0 * ng_o.x + mr1 * ng_o.y + mr2 * ng_o.z;
	if (mdet < 0.0) {
		no  = -no;
		ngo = -ngo;
	}
	float3 n  = normalize(no);
	float3 ng = normalize(ngo);
	if (dot(ng, rd) > 0.0) {
		ng = -ng;
		n  = -n;
	}
	res.n        = n;
	res.ng       = ng;
	res.texcolor = srgb_to_linear(t0.rgb);
	res.rough    = t2.g;
	res.metal    = t2.b;
	return res;
}

float3 trace_samples(uint2 px, uint2 dim, int base_sample, int total_samples, int primary_base, int split, sampler_cache cache, int frame) {
	float3 accum           = float3(0.0, 0.0, 0.0);
	int    primary_samples = total_samples / split;

	for (int p = 0; p < primary_samples; p += 1) {
		int    ray_idx = primary_base + p;
		float2 xy      = float2(px);
		xy.x += rnd(px, ray_idx, 0, cache, frame);
		xy.y += rnd(px, ray_idx, 1, cache, frame);
		float3 cam_rd  = camera_ray_direction(xy / float2(dim) * 2.0 - 1.0, constant_buffer.eye.xyz);

		core_hit ph = core_trace_hit(constant_buffer.eye.xyz, cam_rd, constant_buffer.params0.z);
		if (!ph.hit) {
			float3 texenv = float3(0.0275, 0.0275, 0.0275);
			if (constant_buffer.params0.x >= 0.0) {
				texenv = env_radiance_uv(equirect(cam_rd, constant_buffer.params0.y), abs(constant_buffer.params0.x));
			}
			accum += clamp(texenv, 0.0, 8.0) * float(split);
			continue;
		}
		float3 p_wo = -cam_rd;
		float  p_nv = dot(ph.n, p_wo);
		if (p_nv < 0.001) {
			ph.n = normalize(ph.n + p_wo * (0.001 - p_nv));
			float ndotg = dot(ph.n, ph.ng);
			if (ndotg < 0.001) {
				ph.n = normalize(ph.n + ph.ng * (0.001 - ndotg));
			}
		}

		for (int sub = 0; sub < split; sub += 1) {
			int    sample_index = base_sample + p * split + sub;
			float3 ro           = ph.pos;
			float3 rd           = float3(0.0, 0.0, 1.0);
			float3 throughput   = float3(1.0, 1.0, 1.0);
			float  bsdf_pdf     = -1.0;

			for (int i = 0; i < DEPTH; i += 1) {
				int    dim_base = DIM_BOUNCE + i * DIM_PER_BOUNCE;
				float3 hit;
				float3 n;
				float3 ng;
				float3 texcolor;
				float  roughness;
				float  metalness;
				float3 wo;
				float  ndotv;

				if (i == 0) {
					hit       = ph.pos;
					n         = ph.n;
					ng        = ph.ng;
					texcolor  = ph.texcolor;
					roughness = ph.rough;
					metalness = ph.metal;
					wo        = normalize(constant_buffer.eye.xyz - hit);
					ndotv     = max(dot(n, wo), 0.001);
				}
				else {
					core_hit ch = core_trace_hit(ro, rd, constant_buffer.params0.z);
					if (!ch.hit) {
						float2 env_uv = equirect(rd, constant_buffer.params0.y);
						float3 texenv = env_radiance_uv(env_uv, abs(constant_buffer.params0.x));
						float  weight = 1.0;
#ifdef _ENV_SAMPLING
						if (bsdf_pdf > 0.0 && env_sampling()) {
							weight = mis_weight(bsdf_pdf, env_pdf_uv(env_uv, rd.z));
						}
#endif
						accum += clamp(throughput * texenv * weight, 0.0, 8.0);
						break;
					}
					hit       = ch.pos;
					n         = ch.n;
					ng        = ch.ng;
					texcolor  = ch.texcolor;
					roughness = ch.rough;
					metalness = ch.metal;
					wo        = -rd;
					ndotv     = dot(n, wo);
					if (ndotv < 0.001) {
						break;
					}
				}

				float3 albedo          = surface_albedo(texcolor, metalness);
				float3 f0              = surface_specular(texcolor, metalness);
				float3 spec_weight     = spec_directional_albedo(f0, ndotv, roughness);
				float3 diffuse_weight  = albedo * (1.0 - spec_weight);
				float  ls              = luma(spec_weight);
				float  ld              = luma(diffuse_weight);
				float  specular_chance = clamp(ls / max(ls + ld, 0.00001), 0.05, 0.995);
				float  alpha           = max(roughness * roughness, 0.001);
				float  alpha2          = alpha * alpha;
				float  lambda_v        = smith_lambda(ndotv, alpha2);

#ifdef _ENV_SAMPLING
				if (env_sampling()) {
					env_sample light     = sample_env_rng(px, sample_index, dim_base + DIM_LIGHT, cache, frame, constant_buffer.params0.y);
					float3     wl        = light.dir;
					float      pdf_light = light.pdf;
					if (pdf_light > 0.0 && dot(wl, ng) > 0.0 && dot(wl, n) > 0.0) {
						float4 eval  = bsdf_eval(wl, n, wo, ndotv, diffuse_weight, f0, alpha2, lambda_v, specular_chance);
						float3 f_cos = eval.xyz;
						if (max(max(f_cos.r, f_cos.g), f_cos.b) > 0.0) {
							float3 contrib = throughput * f_cos * env_radiance_uv(light.uv, abs(constant_buffer.params0.x)) * (mis_weight(pdf_light, eval.w) / pdf_light);
							float  sh_s    = shadow_rr_scale(contrib, i, warp_rr_u(px, sample_index, i + 17, frame));
							if (sh_s > 0.0 && !occluded(offset_ray(hit, ng, wl), wl)) {
								accum += clamp(contrib * sh_s, 0.0, 8.0);
							}
						}
					}
				}
#endif
				if (i + 1 >= DEPTH) {
					break;
				}
				tangent_basis nbasis   = create_basis(n);
				float3        tangent  = nbasis.tangent;
				float3        binormal = nbasis.binormal;
				float         f        = rnd(px, sample_index, dim_base + DIM_SELECT, cache, frame);
				float         u1       = rnd(px, sample_index, dim_base + DIM_DIR, cache, frame);
				float         u2       = rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame);

				float next_ndoth = 0.0;
				float next_ndotl = 0.0;
				if (f < specular_chance) {
					float3 v_local = float3(dot(wo, tangent), dot(wo, binormal), ndotv);
					float3 h_local = sample_ggx_vndf(v_local, alpha, u1, u2);
					float3 l_local = reflect(-v_local, h_local);
					if (l_local.z <= 0.0) {
						break;
					}
					rd         = tangent * l_local.x + binormal * l_local.y + n * l_local.z;
					next_ndoth = max(h_local.z, 0.0);
					next_ndotl = l_local.z;
					float lambda_l   = smith_lambda(l_local.z, alpha2);
					float g2_over_g1 = (1.0 + lambda_v) / (1.0 + lambda_v + lambda_l);
					throughput *= f_schlick(f0, max(dot(v_local, h_local), 0.0)) * (g2_over_g1 / specular_chance);
				}
				else {
					rd         = cos_weighted_direction(tangent, binormal, n, u1, u2);
					next_ndotl = sqrt(max(0.0, 1.0 - u1));
					float3 h   = normalize(wo + rd);
					next_ndoth = max(dot(n, h), 0.0);
					throughput *= diffuse_weight / (1.0 - specular_chance);
				}
				if (dot(rd, ng) <= 0.0 || max(max(throughput.r, throughput.g), throughput.b) <= 0.0) {
					break;
				}
#ifdef _ENV_SAMPLING
				if (i == 1) {
					float p_rr = clamp(max(max(throughput.r, throughput.g), throughput.b), 0.1, 0.95);
					if (p_rr < 0.95) {
						float u_rr = hash_unorm(pixel_hash(px, sample_index, dim_base + 577));
						if (u_rr > p_rr) {
							break;
						}
						throughput *= (1.0 / p_rr);
					}
				}
				bsdf_pdf = bsdf_pdf_from_ndoth(next_ndoth, next_ndotl, ndotv, alpha2, lambda_v, specular_chance);
#endif
				ro = offset_ray(hit, ng, rd);
			}
		}
	}
	return accum;
}
#else
float3 trace_samples(uint2 px, uint2 dim, int base_sample, int total_samples, int primary_base, int split, sampler_cache cache, int frame) {
	float  env_str     = abs(constant_buffer.params0.x);
	float  env_angle   = constant_buffer.params0.y;
	float  uv_scale    = constant_buffer.params0.z;
	bool   hide_env    = constant_buffer.params0.x < 0.0;
#ifdef _ENV_SAMPLING
	bool   use_env     = env_sampling();
#else
	bool   use_env     = false;
#endif
#ifdef _VOLUMES
	bool   has_volumes = constant_buffer.params1.y > 0.0;
#else
	bool   has_volumes = false;
#endif
#ifdef _FOG
	bool   has_fog     = constant_buffer.params2.w > 0.0;
#else
	bool   has_fog     = false;
#endif
	uint   matid_mask  = uint(constant_buffer.params3.y);
	uint   medium_mask = uint(constant_buffer.params3.z);
	uint   trans_mask  = uint(constant_buffer.params3.w);
	uint   hair_mask   = uint(constant_buffer.params4.x);
#ifdef _DOF
	float4 lens    = lens_focus();
#else
	float3 eye_pos = constant_buffer.eye.xyz;
#endif

	// Primary-hit cache reused across split subpaths (packed to 7 regs to avoid spills)
	float3 p_hit   = float3(0.0, 0.0, 0.0);
	uint   p_n     = uint(0);
	uint   p_ng    = uint(0);
	uint   p_mat   = uint(0);
	float  p_metal = -1.0;

	float3 accum           = float3(0.0, 0.0, 0.0);
	int    primary_samples = total_samples / split;

	int    p            = 0;
	int    sub          = 0;
	int    i            = -1;
	int    sample_index = 0;
	float3 ro           = float3(0.0, 0.0, 0.0);
	float3 rd           = float3(0.0, 0.0, 1.0);
	float3 throughput   = float3(1.0, 1.0, 1.0);
	float  bsdf_pdf     = -1.0;
#ifdef _GRAINS
	float  rmin         = 0.0001;
#endif
#ifdef _ROULETTE
	int scatters = 0;
#endif
#ifdef _SUBSURFACE
	int    medium_depth    = 0;
	float  medium_sigma    = 0.0;
	float3 medium_log2_col = float3(0.0, 0.0, 0.0);
#endif
#ifdef _TRANSLUCENCY
	int translucent_depth = 0;
#endif
#ifdef _GRAINS
	bool   in_grains     = false;
	float3 grain_p0      = float3(0.0, 0.0, 0.0);
	float3 grain_n       = float3(0.0, 0.0, 1.0);
	float3 grain_base    = float3(0.0, 0.0, 0.0);
	float  grain_rough   = 0.0;
	float  grain_metal   = 0.0;
	int    grain_bounces = 0;
#endif
	int lead = 0;

	while (p < primary_samples) {
		if (i >= DEPTH) {
			sub += 1;
			if (sub >= split) {
				sub = 0;
				p  += 1;
			}
			if (p >= primary_samples) {
				break;
			}
			i = -1;
		}
		if (i < 0) {
			if (sub == 0) {
				p_metal = -1.0;
			}
			sample_index = base_sample + p * split + sub;
			if (sub == 0 || p_metal < 0.0) {
				int ray_idx = sample_index;
				if (sub == 0) {
					ray_idx = primary_base + p;
				}
#ifdef _DOF
				ray cr = camera_ray(px, dim, ray_idx, cache, frame, lens);
				ro     = cr.origin;
				rd     = cr.direction;
#else
				float2 xy = float2(px);
				xy.x += rnd(px, ray_idx, 0, cache, frame);
				xy.y += rnd(px, ray_idx, 1, cache, frame);
				ro = eye_pos;
				rd = camera_ray_direction(xy / float2(dim) * 2.0 - 1.0, eye_pos);
#endif
			}
			throughput        = float3(1.0, 1.0, 1.0);
			bsdf_pdf          = -1.0;
#ifdef _GRAINS
			rmin              = 0.0001;
			in_grains         = false;
			grain_bounces     = 0;
#endif
#ifdef _ROULETTE
			scatters          = 0;
#endif
#ifdef _SUBSURFACE
			medium_depth      = 0;
			medium_sigma      = 0.0;
			medium_log2_col   = float3(0.0, 0.0, 0.0);
#endif
#ifdef _TRANSLUCENCY
			translucent_depth = 0;
#endif
			lead              = 0;
			i                 = 0;
		}
		int dim_base = DIM_BOUNCE + i * DIM_PER_BOUNCE;

			// Shading point, from a surface or a grain
			float3 hit         = float3(0.0, 0.0, 0.0);
			float3 n           = float3(0.0, 0.0, 1.0);
			float3 ng          = float3(0.0, 0.0, 1.0);
			float3 texcolor    = float3(0.0, 0.0, 0.0);
			float  roughness   = 0.5;
			float  metalness   = 0.0;
#ifdef _GRAINS
			bool   grain_shade = false;
#endif
			float3 wo          = -rd;
			float  ndotv       = 1.0;

			if (i == 0 && p_metal >= 0.0) {
				hit       = p_hit;
				wo        = normalize(constant_buffer.eye.xyz - p_hit);
				n         = unpack_oct(p_n);
				ng        = unpack_oct(p_ng);
				float3 c  = float3(float(p_mat & uint(255)), float((p_mat >> uint(8)) & uint(255)), float((p_mat >> uint(16)) & uint(255))) * (1.0 / 255.0);
				texcolor  = srgb_to_linear(c);
				roughness = float(p_mat >> uint(24)) * (1.0 / 255.0);
				metalness = p_metal;
				ndotv     = max(dot(n, wo), 0.001);
			}
			else {
				bool     special_primary = false;
				float4   tex0            = float4(0.0, 0.0, 0.0, 1.0);
				float4   tex1            = float4(0.0, 0.0, 0.0, 0.0);
				float4   tex2            = float4(0.0, 0.0, 0.0, 0.0);
				bool     back_face       = false;
				bool     normal_map      = false;
				uint2    size1           = uint2(uint(1), uint(1));
				float3   e1              = float3(1.0, 0.0, 0.0);
				float3   e2              = float3(0.0, 1.0, 0.0);
				float2   uv0             = float2(0.0, 0.0);
				float2   uv1             = float2(0.0, 0.0);
				float2   uv2             = float2(0.0, 0.0);
				float3   n_object        = float3(0.0, 0.0, 1.0);
				float3x3 obj_to_world;

				ray_query q;
#ifdef _GRAINS
				ray_query_trace(q, scene, make_ray(ro, rd, rmin));
				rmin           = 0.0001;
#else
				ray_query_trace(q, scene, make_ray(ro, rd, 0.0001));
#endif
				bool scene_hit = ray_query_hit(q);

#ifdef _FOG
		bool can_fog = has_fog;
#ifdef _GRAINS
		can_fog = can_fog && !in_grains;
#endif
#ifdef _SUBSURFACE
		can_fog = can_fog && medium_depth == 0;
#endif
		float fog_t = -1.0;
		if (can_fog) {
			float fseg = 100.0;
			if (scene_hit) {
				fseg = ray_query_distance(q);
			}
			float fog_tau = 0.0 - log(max(1.0 - rnd(px, sample_index, dim_base + DIM_MEDIUM, cache, frame), 0.0000001));
			fog_t         = fog_sample_distance(ro, rd, fseg, fog_tau);
		}
#endif

#ifdef _VOLUMES
		// Through the smoke and flame on the way to the hit
		bool can_vol = has_volumes;
#ifdef _GRAINS
		can_vol = can_vol && !in_grains;
#endif
		if (can_vol) {
			float seg = 100.0;
			if (scene_hit) {
				seg = ray_query_distance(q);
			}
#ifdef _FOG
			if (fog_t >= 0.0) {
				seg = min(seg, fog_t);
			}
#endif
			float u_vol = rnd(px, sample_index, dim_base + DIM_MEDIUM, cache, frame);
#ifdef _FOG
			if (has_fog) {
				u_vol = hash_unorm(pixel_hash(px, sample_index, dim_base + 2713));
			}
#endif
			float tau_target = 0.0 - log(max(1.0 - u_vol, 0.0000001));
			float jitter     = hash_unorm(pixel_hash(px, sample_index, dim_base + 977));
			float step_cells = 2.0; // Coarser after a bounce
			if (i == lead) {
				step_cells = 0.5;
			}
			uint        seed = pixel_hash(px, sample_index, dim_base + 1931);
			volume_path vp   = volume_march(ro, rd, seg, tau_target, jitter, step_cells, seed, false);
			if (i == lead) {
				accum += throughput * vp.emission;
			}
			else {
				accum += clamp(throughput * vp.emission, 0.0, 12.0);
			}
			if (vp.state == 2) {
				i = DEPTH;
				continue;
			}
			throughput *= vp.trans;
			if (vp.state == 1) {
#ifdef _ROULETTE
				if (scatters >= rr_start) {
					float rr = roulette(throughput, rnd(px, sample_index, dim_base + DIM_RR, cache, frame));
					if (rr == 0.0) {
						i = DEPTH;
						continue;
					}
					throughput *= rr;
				}
				scatters += 1;
#endif
				ro = ro + rd * vp.t;
#ifdef _ENV_SAMPLING
				// Light of the environment scattered toward the ray, through the gas around
				if (use_env) {
					env_sample light = sample_env_rng(px, sample_index, dim_base + DIM_LIGHT, cache, frame, env_angle);
					if (light.pdf > 0.0 && !occluded(ro, light.dir)) {
						float3 tr = gas_transmittance(ro, light.dir, px, sample_index, dim_base + 3747, has_volumes, has_fog);
						accum += clamp(throughput * tr * env_radiance_uv(light.uv, env_str) * (VOLUME_PHASE * mis_weight(light.pdf, VOLUME_PHASE) / light.pdf), 0.0, 8.0);
					}
				}
#endif
				// Scattered evenly in all directions, the dimensions of a surface bounce are free here
				rd = uniform_sphere(rnd(px, sample_index, dim_base + DIM_DIR, cache, frame),
				                    rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame));
#ifdef _ENV_SAMPLING
				bsdf_pdf = VOLUME_PHASE;
#endif
				i += 1;
				continue;
			}
		}
#endif

#ifdef _FOG
		if (fog_t >= 0.0) {
			throughput *= min(constant_buffer.params2.rgb, float3(0.95, 0.95, 0.95));
#ifdef _ROULETTE
			if (scatters >= rr_start) {
				float rr = roulette(throughput, rnd(px, sample_index, dim_base + DIM_RR, cache, frame));
				if (rr == 0.0) {
					i = DEPTH;
					continue;
				}
				throughput *= rr;
			}
			scatters += 1;
#endif
			ro = ro + rd * fog_t;
#ifdef _ENV_SAMPLING
			if (use_env) {
				env_sample light = sample_env_rng(px, sample_index, dim_base + DIM_LIGHT, cache, frame, env_angle);
				if (light.pdf > 0.0 && !occluded(ro, light.dir)) {
					float  phase = hg_phase(dot(rd, light.dir), FOG_ANISOTROPY);
					float3 tr    = gas_transmittance(ro, light.dir, px, sample_index, dim_base + 4219, has_volumes, has_fog);
					accum += clamp(throughput * tr * env_radiance_uv(light.uv, env_str) * (phase * mis_weight(light.pdf, phase) / light.pdf), 0.0, 8.0);
				}
			}
#endif
			float3 prev_dir = rd;
			rd              = sample_hg(prev_dir, FOG_ANISOTROPY, rnd(px, sample_index, dim_base + DIM_DIR, cache, frame),
			                            rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame));
#ifdef _ENV_SAMPLING
			bsdf_pdf = hg_phase(dot(prev_dir, rd), FOG_ANISOTROPY);
#endif
			i += 1;
			continue;
		}
#endif

#ifdef _GRAINS
		grain_hit gh;
		gh.pos   = ro;
		gh.nor   = float3(0.0, 0.0, 1.0);
		gh.id    = uint(0);
		gh.state = 0;
		if (in_grains) {
			float t_limit = 100.0;
			if (scene_hit) {
				t_limit = ray_query_distance(q);
			}
			gh = trace_grains(ro, rd, grain_p0, grain_n, false, t_limit);
			if (gh.state == 0) {
				i = DEPTH;
				continue;
			}
			if (gh.state == 1) {
				grain_shade = true;
			}
			else {
				in_grains = false; // On to whatever the ray meets
			}
		}
#endif

#ifdef _GRAINS
		if (!grain_shade) {
#endif
			if (!scene_hit) {
#ifdef _SUBSURFACE
				if (medium_depth > 0) {
					// Open-body volumetric scattering (e.g., deep ocean plane with no seabed below)
					float sigma = medium_sigma * float(medium_depth);
					if (sigma <= 0.0001) {
						i = DEPTH;
						continue;
					}
					float ts = -log(max(1.0 - rnd(px, sample_index, dim_base + DIM_MEDIUM, cache, frame), 0.0000001)) / sigma;
					throughput *= exp2(medium_log2_col * ts);
					if (max(max(throughput.r, throughput.g), throughput.b) <= 0.0001) {
						i = DEPTH;
						continue;
					}
#ifdef _ROULETTE
					if (scatters >= rr_start) {
						float rr = roulette(throughput, warp_rr_u(px, sample_index, i, frame));
						if (rr == 0.0) {
							i = DEPTH;
							continue;
						}
						throughput *= rr;
					}
					scatters += 1;
#endif
					ro       = ro + rd * ts;
					rd       = uniform_sphere(rnd(px, sample_index, dim_base + DIM_MEDIUM + 1, cache, frame),
					                          rnd(px, sample_index, dim_base + DIM_MEDIUM + 2, cache, frame));
					bsdf_pdf = -1.0;
					i += 1;
					continue;
				}
#endif
				float3 texenv;
				float  weight = 1.0;
				if (i == lead && hide_env) {
					texenv = float3(0.0275, 0.0275, 0.0275);
				}
				else {
					float2 env_uv = equirect(rd, env_angle);
					texenv        = env_radiance_uv(env_uv, env_str);
#ifdef _ENV_SAMPLING
					if (bsdf_pdf > 0.0 && use_env) {
						weight = mis_weight(bsdf_pdf, env_pdf_uv(env_uv, rd.z));
					}
#endif
				}
				float3 sky = clamp(throughput * texenv * weight, 0.0, 8.0);
				if (split > 1 && sub == 0 && i == 0 && !has_volumes && !has_fog) {
					accum += sky * float(split);
					sub = split;
					i = DEPTH;
					continue;
				}
				accum += sky;
				i = DEPTH;
				continue;
			}

			float ray_t = ray_query_distance(q);

#ifdef _SUBSURFACE
			if (medium_depth > 0) {
				// Free flight through the medium, scatter before the surface or absorb along the way
				float sigma = medium_sigma * float(medium_depth);
				float ts    = ray_t + 1.0;
				if (sigma > 0.0) {
					ts = -log(max(1.0 - rnd(px, sample_index, dim_base + DIM_MEDIUM, cache, frame), 0.0000001)) / sigma;
				}
				if (ts < ray_t) {
					throughput *= exp2(medium_log2_col * ts);
					if (max(max(throughput.r, throughput.g), throughput.b) <= 0.0001) {
						i = DEPTH;
						continue;
					}
#ifdef _ROULETTE
					if (scatters >= rr_start) {
						float rr = roulette(throughput, warp_rr_u(px, sample_index, i, frame));
						if (rr == 0.0) {
							i = DEPTH;
							continue;
						}
						throughput *= rr;
					}
					scatters += 1;
#endif
					ro       = ro + rd * ts;
					rd       = uniform_sphere(rnd(px, sample_index, dim_base + DIM_MEDIUM + 1, cache, frame),
					                          rnd(px, sample_index, dim_base + DIM_MEDIUM + 2, cache, frame));
					bsdf_pdf = -1.0; // Not covered by light sampling
					i += 1;
					continue;
				}
				throughput *= exp2(medium_log2_col * ray_t);
				if (max(max(throughput.r, throughput.g), throughput.b) <= 0.0001) {
					i = DEPTH;
					continue;
				}
			}
#endif

			uint   g            = ray_query_geometry(q);
			float2 barycentrics = ray_query_barycentrics(q);
			uint4  a0           = ray_query_vertex(q, 0); // posxy, poszw, nor, tex
			uint4  a1           = ray_query_vertex(q, 1);
			uint4  a2           = ray_query_vertex(q, 2);

			uv0        = s16_to_f32(a0.w);
			uv1        = s16_to_f32(a1.w);
			uv2        = s16_to_f32(a2.w);
			float2 vuv = hit_attribute2d(uv0, uv1, uv2, barycentrics);

#ifdef _VOLUMES
			if (volume_geometry(g)) {
				// Motion-blurred spark streak: emit additively and continue straight through so flames behind stay luminous
				float3 semit = throughput * fire_color(vuv.x) * ((0.0 - max(vuv.y, -1.0)) * FIRE_EMISSION_SCALE);
				if (i > lead) {
					semit = clamp(semit, 0.0, 4.0);
				}
				accum += semit;
				ro = ro + rd * (ray_t + 0.002);
				i += 1;
				if (i == lead + 1) {
					lead = i;
				}
				continue;
			}
#endif

			float2 ftc    = frac(vuv * uv_scale);
			uint2  size0  = geometry_texture0_size(g);
			uint2  size2  = geometry_texture2_size(g);
			uint2  texel0 = uint2(ftc * float2(size0));
			uint2  texel2 = uint2(ftc * float2(size2));

#ifdef _INDIRECT_SKIP_NORMAL
			bool fetch_tex1 = false;
			normal_map      = false;
#else
			bool fetch_tex1 = (i == lead) || geom_in_mask(g, matid_mask);
			normal_map      = i == lead;
#endif

			bool is_grain = false;
#ifdef _GRAINS
			is_grain = grain_geometry(g);
#endif
			bool is_hair = false;
#ifdef _HAIR
			is_hair = (hair_mask != uint(0)) && geom_in_mask(g, hair_mask);
			if (is_hair) {
				fetch_tex1 = true;
			}
#endif
			// Issue texture fetches back-to-back to overlap memory latency with vertex/normal math
			if (!is_grain) {
				tex0 = geometry_texture0(g, texel0);
				if (fetch_tex1) {
					size1 = geometry_texture1_size(g);
					tex1  = geometry_texture1(g, uint2(ftc * float2(size1)));
				}
				tex2 = geometry_texture2(g, texel2);
			}

			hit = ro + rd * ray_t;

			float2 zw0 = s16_to_f32(a0.y);
			float2 zw1 = s16_to_f32(a1.y);
			float2 zw2 = s16_to_f32(a2.y);
			float3 vp0 = float3(s16_to_f32(a0.x), zw0.x);
			float3 vp1 = float3(s16_to_f32(a1.x), zw1.x);
			float3 vp2 = float3(s16_to_f32(a2.x), zw2.x);
			float3 vn0 = float3(s16_to_f32(a0.z), zw0.y);
			float3 vn1 = float3(s16_to_f32(a1.z), zw1.y);
			float3 vn2 = float3(s16_to_f32(a2.z), zw2.y);

			n_object = hit_attribute(vn0, vn1, vn2, barycentrics);
			if (normal_map && (size1.x > uint(1) || abs(tex1.r - 0.5) > 0.01 || abs(tex1.g - 0.5) > 0.01)) {
				n_object = normalize(n_object);
			}

			e1 = vp1 - vp0;
			e2 = vp2 - vp0;
			ng = cross(e1, e2);
			if (dot(ng, ng) <= 0.00000000000000000001) {
				ng = n_object;
			}
			if (dot(ng, n_object) < 0.0) {
				ng = -ng;
			}

			obj_to_world    = ray_query_object_to_world(q);
			float3 mc0      = obj_to_world * float3(1.0, 0.0, 0.0);
			float3 mc1      = obj_to_world * float3(0.0, 1.0, 0.0);
			float3 mc2      = obj_to_world * float3(0.0, 0.0, 1.0);
			float3 mr0      = cross(mc1, mc2);
			float3 mr1      = cross(mc2, mc0);
			float3 mr2      = cross(mc0, mc1);
			float  mdet     = dot(mc0, mr0);
			float3 n_out    = mr0 * n_object.x + mr1 * n_object.y + mr2 * n_object.z;
			float3 ng_out   = mr0 * ng.x + mr1 * ng.y + mr2 * ng.z;
			if (mdet < 0.0) {
				n_out  = -n_out;
				ng_out = -ng_out;
			}
			n  = normalize(n_out);
			ng = normalize(ng_out);

			back_face = dot(ng, rd) > 0.0;
			if (back_face) {
				ng = -ng;
				n  = -n;
			}

#ifdef _GRAINS
			if (is_grain) {
				if (lead == i) {
					lead += 1;
				}
				if (back_face) {
					// Leaving the sand, not a surface
					ro = offset_ray(hit, ng, rd);
					i += 1;
					continue;
				}
				uint2  gtexel  = drawn_texel(g, texel0, size0);
				uint2  gtexel2 = gtexel;
				if (size2.x <= uint(1)) {
					gtexel2 = uint2(uint(0), uint(0));
				}
				float4 gtex0  = geometry_texture0(g, gtexel);
				float4 gtex2  = geometry_texture2(g, gtexel2);
				// The smooth normal bounds the grains, facets of the quantized mesh can be far off.
				// Where the ray would not run into the grains below it, the facet it hit does
				in_grains   = true;
				grain_p0    = hit;
				grain_n     = n;
				if (dot(rd, n) > -0.05) {
					grain_n = ng;
				}
				grain_base  = srgb_to_linear(gtex0.rgb);
				grain_rough = gtex2.g;
				grain_metal = gtex2.b;
				// Back up to where the ray crossed the top of the grains, the way there is clear,
				// and trace again past this hit for where the ray leaves the mesh
				float back = min(GRAIN_TOP / max(-dot(rd, grain_n), 0.05), ray_t * 0.999);
				ro         = hit - rd * back;
				rmin       = back + 0.0001;
				i += 1;
				continue;
			}
#endif

			texcolor = srgb_to_linear(tex0.rgb);

#ifdef _SUBSURFACE
			int  matid          = int(tex1.a * 255.0 + 0.5) % 3;
			bool medium_surface = matid == 2;
#else
			bool medium_surface = false;
#endif

#ifdef _TRANSLUCENCY
			if (!medium_surface && tex0.a < 1.0 && back_face && translucent_depth > 0) {
				throughput *= pow(max(texcolor, 0.001), ray_t * tex0.a);
			}
#endif

#ifdef _EMISSION
#ifdef _SUBSURFACE
			if (matid == 1) {
#else
			if (int(tex1.a * 255.0 + 0.5) % 3 == 1) { // matid
#endif
				float3 emit = throughput * texcolor * 100.0;
				if (split > 1 && sub == 0 && i == 0 && !has_volumes && !has_fog) {
					accum += emit * float(split);
					sub = split;
					i = DEPTH;
					continue;
				}
				accum += emit;
				i = DEPTH;
				continue;
			}
#endif

#ifdef _HAIR
			if (is_hair) {
				bool   has_hmat = tex1.b <= 0.5;
				float2 d1       = uv1 - uv0;
				float2 d2       = uv2 - uv0;
				if (has_hmat || dot(d1, d1) + dot(d2, d2) < 0.000001) {
					float  d01   = dot(vn0, vn1);
					float  d02   = dot(vn0, vn2);
					float  d12   = dot(vn1, vn2);
					float3 t_obj = vp2 - vp1;
					if (d01 > 0.98 && d02 > 0.98) {
						t_obj = e1;
						if (dot(e2, e2) > dot(e1, e1)) {
							t_obj = e2;
						}
					}
					else if (d01 >= d02 && d01 >= d12) {
						t_obj = e1;
					}
					else if (d02 >= d12) {
						t_obj = e2;
					}
					float3 hair_t    = normalize(obj_to_world * t_obj);
					float3 we1       = obj_to_world * e1;
					float3 we2       = obj_to_world * e2;
					float  hair_diam = clamp(sqrt(min(dot(we1, we1), dot(we2, we2))) * 1.45, 0.0008, 0.02);

					float bm = clamp(tex2.g, 0.06, 1.0);
					float bn = clamp(bm * 1.15, 0.16, 0.70);
					float ct = 0.45;
					float su = 0.28;
					float rc = 0.20;
					if (has_hmat) {
						bn = clamp(tex2.r, 0.06, 1.0);
						ct = clamp(tex2.b, 0.0, 1.0);
						su = clamp(tex1.r, 0.0, 1.0);
						rc = clamp(tex1.g, 0.0, 1.0);
					}

					float3 hb = clamp(texcolor, float3(0.002, 0.002, 0.002), float3(0.98, 0.98, 0.98));
					if (rc > 0.001) {
						uint  sh = hash_u32(uint(frac(uv0.x) * 32767.0 + 0.5) ^ hash_u32(uint(frac(uv0.y) * 32767.0 + 0.5) * uint(2654435761)));
						float s1 = hash_unorm(sh);
						float s2 = hash_unorm(hash_u32(sh + uint(17)));
						hb       = clamp(hb * exp2((s1 - 0.5) * rc * 1.25) * lerp(float3(1.0, 1.0, 1.0), lerp(float3(0.92, 0.99, 1.08), float3(1.09, 0.99, 0.89), s2), rc), 0.002, 0.98);
					}

					float3 h_wo = -rd;
					float  sto  = clamp(dot(h_wo, hair_t), -0.9999, 0.9999);
					float  cto  = sqrt(max(1.0 - sto * sto, 0.000001));
					float3 ur   = h_wo - hair_t * sto;
					if (dot(ur, ur) > 0.00000001) {
						ur = normalize(ur);
					}
					else {
						ur = create_basis(hair_t).tangent;
					}
					float3 vr = cross(hair_t, ur);

					// Chiang absorption, cuticle tilt shifts, lobe variances & Fresnel
					float  dc  = 5.969 + bn * (-0.215 + bn * (2.532 + bn * (-10.73 + bn * 5.574)));
					float3 lc  = log(hb) / max(dc, 0.5);
					float3 sig = lc * lc;
					float  to  = atan2(sto, cto);
					float  alp = su * 0.1745329;
					float  tr  = clamp(to - 2.0 * alp, -1.56, 1.56);
					float  ttt = clamp(to + alp, -1.56, 1.56);
					float  ttr = clamp(to + 4.0 * alp, -1.56, 1.56);
					float4 cs0 = float4(cos(tr), sin(tr), cos(ttt), sin(ttt));
					float2 cs2 = float2(cos(ttr), sin(ttr));

					float  bmr  = lerp(bm, bm * 0.60, ct);
					float  vref = clamp(bm * bm * 1.05, 0.004, 1.8);
					float3 vv   = float3(clamp(bmr * bmr * 1.05, 0.003, 1.8), max(vref * 0.25, 0.003), min(vref * 4.0, 2.4));
					float3 iv   = float3(1.0, 1.0, 1.0) / vv;
					float3 e2v  = exp(-2.0 * iv);
					float3 mn   = iv / max(float3(1.0, 1.0, 1.0) - e2v, float3(0.00001, 0.00001, 0.00001));
					float  sw   = clamp((0.18 * bn + 0.72 * bn * bn) * 0.65, 0.08, 1.5);
					float2 ts   = float2(sw, sw * 2.2);
					float2 its  = float2(1.0, 1.0) / ts;
					float2 tk   = exp(-PI * its);
					float2 tn   = its / max((float2(1.0, 1.0) - tk) / (float2(1.0, 1.0) + tk), float2(0.00001, 0.00001));

					float  hf0  = fresnel_dielectric(max(cto * 0.835, 0.02), 0.645161);
					float  hfr  = clamp(hf0 * lerp(0.55, 1.55, ct) + ct * 0.028, 0.015, 0.88);
					float  hint = clamp(0.14 + hf0 * 2.4, 0.16, 0.48);
					float3 htr  = exp(-sig * (1.75 / sqrt(max(1.0 - sto * sto * 0.41623, 0.08))));
					float  hrem = max(1.0 - hfr, 0.0);
					float3 a_r  = float3(hfr, hfr, hfr);
					float3 a_tt = htr * (hrem * (1.0 - hint));
					float3 a_tr = htr * htr * (hrem * hint);
					float3 w_p  = float3(max(luma(a_r), 0.001), max(luma(a_tt), 0.001), max(luma(a_tr), 0.001));
					w_p         = w_p / (w_p.x + w_p.y + w_p.z);

#ifdef _ENV_SAMPLING
					if (use_env) {
						env_sample lgt = sample_env_rng(px, sample_index, dim_base + DIM_LIGHT, cache, frame, env_angle);
						if (lgt.pdf > 0.0) {
							float  lst = clamp(dot(lgt.dir, hair_t), -0.9999, 0.9999);
							float  lct = sqrt(max(1.0 - lst * lst, 0.000001));
							float  lpa = abs(atan2(dot(lgt.dir, vr), dot(lgt.dir, ur)));
							float4 he  = hair_eval_ang(a_r, a_tt, a_tr, w_p, iv, mn, its, tn, cs0, cs2, lst, lct, lpa);
							if (he.w > 0.000001) {
								float3 contrib = throughput * he.xyz * env_radiance_uv(lgt.uv, env_str) * (mis_weight(lgt.pdf, he.w) / lgt.pdf);
								float  sh_s    = shadow_rr_scale(contrib, scatters, warp_rr_u(px, sample_index, i + 17, frame));
								if (sh_s > 0.0) {
									float3 so = hit + ng * 0.0004;
									if (dot(lgt.dir, ng) < 0.0) {
										so = hit + lgt.dir * hair_diam;
									}
									if (!occluded(so, lgt.dir)) {
										accum += clamp(contrib * sh_s, 0.0, 8.0);
									}
								}
							}
						}
					}
#endif
					if (i + 1 >= DEPTH) {
						i = DEPTH;
						continue;
					}
					float sel = rnd(px, sample_index, dim_base + DIM_SELECT2, cache, frame);
					float u1  = rnd(px, sample_index, dim_base + DIM_DIR, cache, frame);
					float u2  = rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame);
					float u3  = hash_unorm(pixel_hash(px, sample_index, dim_base + 733));
					float sti = 0.0;
					float phi = 0.0;
					float pa  = 0.0;
					if (sel < w_p.x) {
						sti      = hair_sample_sin_ti(cs0.x, cs0.y, vv.x, e2v.x, u1, u2);
						float sp = clamp(2.0 * u3 - 1.0, -0.9999, 0.9999);
						phi      = 2.0 * atan2(sp, sqrt(max(1.0 - sp * sp, 0.0)));
						pa       = abs(phi);
					}
					else if (sel < w_p.x + w_p.y) {
						sti      = hair_sample_sin_ti(cs0.z, cs0.w, vv.y, e2v.y, u1, u2);
						float dp = hair_sample_tlog(u3, ts.x, tk.x);
						phi      = PI - dp;
						pa       = PI - abs(dp);
					}
					else {
						sti = hair_sample_sin_ti(cs2.x, cs2.y, vv.z, e2v.z, u1, u2);
						phi = hair_sample_tlog(u3, ts.y, tk.y);
						pa  = abs(phi);
					}
					float  cti = sqrt(max(1.0 - sti * sti, 0.000001));
					float3 nd  = hair_t * sti + (ur * cos(phi) + vr * sin(phi)) * cti;
					float4 he  = hair_eval_ang(a_r, a_tt, a_tr, w_p, iv, mn, its, tn, cs0, cs2, sti, cti, pa);
					if (he.w <= 0.000001) {
						i = DEPTH;
						continue;
					}
					throughput *= he.xyz / he.w;
#ifdef _ROULETTE
					scatters += 1;
					if (scatters >= rr_start + 2) {
						float rr = roulette(throughput, warp_rr_u(px, sample_index, i + 1, frame));
						if (rr == 0.0) {
							i = DEPTH;
							continue;
						}
						throughput *= rr;
					}
#endif
					ro = hit + ng * 0.0004;
					if (dot(nd, ng) < 0.0) {
						ro = hit + nd * hair_diam;
					}
					rd       = nd;
					bsdf_pdf = he.w;
					i += 1;
					continue;
				}
			}
#endif

			if (normal_map && (size1.x > uint(1) || abs(tex1.r - 0.5) > 0.01 || abs(tex1.g - 0.5) > 0.01)) {
				float3 n_rgb = tex1.rgb;
#ifdef _SUBSURFACE
				if (medium_surface) {
					n_rgb = sample_geom_tex1_rgb(g, ftc, size1);
				}
#endif
				tangent_basis uv_basis = create_uv_basis_edges(obj_to_world * e1, obj_to_world * e2, uv0, uv1, uv2, n);
				float3        uv_t     = uv_basis.tangent;
				float3        uv_b     = uv_basis.binormal;
				if (back_face) {
					uv_b = -uv_b;
				}
				float3 tn = normalize(n_rgb * 2.0 - 1.0);
				n         = normalize(uv_t * tn.x - uv_b * tn.y + n * tn.z);
				if (dot(n, ng) < 0.0001) {
					n = normalize(n + ng * (0.0001 - dot(n, ng)));
				}
			}

#ifdef _SUBSURFACE
			if (medium_surface) {
				special_primary = true;
				float foam_a = medium_foam_alpha(tex2);
				bool  as_foam = foam_a > 0.001 && hash_unorm(pixel_hash(px, sample_index, dim_base + 911)) < foam_a;
				if (as_foam) {
					tex2 = float4(1.0, clamp(tex2.g, 0.04, 0.90), 0.0, 0.0);
				}
				else {
					float ior = 1.0 + tex2.b;
					if (ior <= 1.001 && tex2.r > 0.96) {
						if (lead == i) {
							lead += 1;
						}
						ro = hit + rd * 0.00004;
						i += 1;
						continue;
					}
					bool   entering = !back_face;
					bool   crosses  = true;
					float3 sdir     = rd;
					if (ior > 1.001) {
						float3 mwo = -rd;
						float  nv  = dot(n, mwo);
						if (nv < 0.001) {
							n = normalize(n + mwo * (0.001 - nv));
							if (dot(n, ng) < 0.001) {
								n = normalize(n + ng * (0.001 - dot(n, ng)));
							}
						}
						tangent_basis mbasis  = create_basis(n);
						float         malpha  = max(tex2.g * tex2.g, 0.001);
						float3        v_local = float3(dot(mwo, mbasis.tangent), dot(mwo, mbasis.binormal), max(dot(mwo, n), 0.001));
						float3        h_local = sample_ggx_vndf(v_local, malpha, rnd(px, sample_index, dim_base + DIM_DIR, cache, frame),
						                                        rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame));
						float3        h       = normalize(mbasis.tangent * h_local.x + mbasis.binormal * h_local.y + n * h_local.z);
						float         eta     = 1.0 / ior;
						if (!entering) {
							eta = ior;
						}
						float  cos_i = max(dot(mwo, h), 0.0);
						float3 t     = refract_dir(rd, h, eta);
						if (rnd(px, sample_index, dim_base + DIM_SELECT, cache, frame) < fresnel_dielectric(cos_i, eta) || dot(t, t) == 0.0) {
							sdir    = reflect(rd, h);
							crosses = false;
							float sg = dot(sdir, ng);
							if (sg <= 0.0) {
								sdir = normalize(sdir + ng * (0.005 - sg));
							}
						}
						else {
							sdir = normalize(t);
							if (dot(sdir, ng) >= 0.0) {
								sdir = rd;
							}
						}
					}
					if (crosses) {
						if (entering) {
							medium_depth   += 1;
							float w_occ     = lerp(tex2.r, 0.96, foam_a);
							medium_sigma    = (1.0 - w_occ) * (1.0 - w_occ) * 16.0;
							medium_log2_col = log(max(texcolor, float3(0.001, 0.001, 0.001))) * 1.44269504;
							bsdf_pdf        = -1.0;
						}
						else if (medium_depth > 0) {
							medium_depth -= 1;
						}
						else {
							bsdf_pdf = -1.0;
						}
					}
					else {
						bsdf_pdf = -1.0;
					}
					rd = sdir;
					ro = offset_ray(hit, ng, sdir);
					i += 1;
					continue;
				}
			}
#endif
#ifdef _GRAINS
		}

		if (grain_shade) {
			hit      = gh.pos;
			n        = gh.nor;
			ng       = gh.nor;
			texcolor = grain_color(grain_base, gh.id);
			float u  = hash_unorm(hash_u32(gh.id + uint(14)));
			tex2     = float4(1.0, saturate(grain_rough * (0.45 + 0.5 * u)), grain_metal, 0.0);
		}
#endif

#ifdef _TRANSLUCENCY
		if (trans_mask != uint(0) && tex0.a < 1.0) {
			special_primary = true;
			if (rnd(px, sample_index, dim_base + DIM_SELECT, cache, frame) > tex0.a) {
				if (!back_face) {
					translucent_depth += 1;
				}
				else if (translucent_depth > 0) {
					translucent_depth -= 1;
				}
				tangent_basis sbasis = create_basis(rd);
				float3        sdir   = cos_weighted_direction(sbasis.tangent, sbasis.binormal, rd, rnd(px, sample_index, dim_base + DIM_DIR, cache, frame),
				                                              rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame));
				rd                   = normalize(lerp(rd, sdir, tex2.g * tex2.g * 0.5));
				ro                   = offset_ray(hit, ng, rd);
				bsdf_pdf             = -1.0;
				i += 1;
				continue;
			}
		}
#endif

		ndotv = dot(n, wo);
		if (ndotv < 0.001) {
			if (i > lead) {
				i = DEPTH;
				continue;
			}
			n           = normalize(n + wo * (0.001 - ndotv));
			float ndotg = dot(n, ng);
			if (ndotg < 0.001) {
				n = normalize(n + ng * (0.001 - ndotg));
			}
			ndotv = max(dot(n, wo), 0.001);
		}

		roughness = tex2.g;
		metalness = tex2.b;
#ifdef _GRAINS
		bool can_cache = !grain_shade;
#else
		bool can_cache = true;
#endif
		if (split > 1 && sub == 0 && i == 0 && lead == 0 && can_cache && !special_primary && !has_volumes && !has_fog) {
			p_hit   = hit;
			p_n     = pack_oct(n);
			p_ng    = pack_oct(ng);
			p_mat   = pack_u8x4(tex0.r, tex0.g, tex0.b, roughness);
			p_metal = metalness;
		}
			}

		float3 albedo         = surface_albedo(texcolor, metalness);
		float3 f0             = surface_specular(texcolor, metalness);
		float3 spec_weight    = spec_directional_albedo(f0, ndotv, roughness);
		float3 diffuse_weight = albedo * (1.0 - spec_weight);

		float ls              = luma(spec_weight);
		float ld              = luma(diffuse_weight);
		float specular_chance = clamp(ls / max(ls + ld, 0.00001), 0.05, 0.995);

		float alpha    = max(roughness * roughness, 0.001);
		float alpha2   = alpha * alpha;
		float lambda_v = smith_lambda(ndotv, alpha2);

#ifdef _ENV_SAMPLING
		if (use_env) {
			env_sample light     = sample_env_rng(px, sample_index, dim_base + DIM_LIGHT, cache, frame, env_angle);
			float3     wl        = light.dir;
			float      pdf_light = light.pdf;
			if (pdf_light > 0.0 && dot(wl, ng) > 0.0 && dot(wl, n) > 0.0) {
				float4 eval  = bsdf_eval(wl, n, wo, ndotv, diffuse_weight, f0, alpha2, lambda_v, specular_chance);
				float3 f_cos = eval.xyz;
				if (max(max(f_cos.r, f_cos.g), f_cos.b) > 0.0) {
					float3 contrib = throughput * f_cos * env_radiance_uv(light.uv, env_str) * (mis_weight(pdf_light, eval.w) / pdf_light);
#ifdef _ROULETTE
					int sh_depth = scatters;
#else
					int sh_depth = i;
#endif
					float sh_s = shadow_rr_scale(contrib, sh_depth, warp_rr_u(px, sample_index, i + 17, frame));
					if (sh_s > 0.0) {
						contrib *= sh_s;
						float3 shadow_origin = offset_ray(hit, ng, wl);
						bool   blocked       = false;
#ifdef _GRAINS
						if (grain_shade) {
							// Through the grains up to what the ray meets, past the sand mesh when leaving it
							ray sr;
							sr.origin    = shadow_origin;
							sr.direction = wl;
							sr.min       = 0.0001;
							sr.max       = 100.0;
							ray_query sq;
							ray_query_trace(sq, scene, sr);
							float t_limit = sr.max;
							if (ray_query_hit(sq)) {
								t_limit = ray_query_distance(sq);
							}
							grain_hit sh = trace_grains(shadow_origin, wl, grain_p0, grain_n, true, t_limit);
							blocked      = sh.state != 2;
							if (!blocked && ray_query_hit(sq)) {
								blocked = !grain_geometry(ray_query_geometry(sq)) ||
								          !leaving_mesh(ray_query_vertex(sq, 0), ray_query_vertex(sq, 1), ray_query_vertex(sq, 2),
								                        ray_query_barycentrics(sq), ray_query_object_to_world(sq), wl);
								shadow_origin = shadow_origin + wl * (t_limit + 0.0001);
							}
						}
#endif
						if (!blocked) {
							float3 med_tr = float3(1.0, 1.0, 1.0);
							bool   vis    = true;
#ifdef _SUBSURFACE
							if (medium_mask != uint(0) && (medium_depth > 0 || lead > 0)) {
								bool do_caustics = true;
#ifdef _ROULETTE
								do_caustics = scatters == 0;
#endif
								med_tr = medium_light_transmission(shadow_origin, wl, medium_log2_col, medium_sigma, uv_scale, medium_depth > 0, medium_mask, do_caustics);
								vis    = max(max(med_tr.r, med_tr.g), med_tr.b) > 0.0001;
							}
							else {
								vis = !occluded(shadow_origin, wl);
							}
#else
							vis = !occluded(shadow_origin, wl);
#endif
							if (vis) {
								contrib *= med_tr;
#ifdef _VOLUMES
								if (has_volumes) {
									contrib *= gas_transmittance(shadow_origin, wl, px, sample_index, dim_base + 3301, has_volumes, has_fog);
								}
#endif
#ifdef _FOG
								if (!has_volumes && has_fog) {
									contrib *= exp(-fog_optical_depth(shadow_origin, wl, FOG_MAX_DIST));
								}
#endif
								accum += clamp(contrib, 0.0, 8.0);
							}
						}
					}
				}
			}
		}
#endif

#ifdef _GRAINS
		// Fast grain
		if (grain_shade) {
			grain_bounces += 1;
			if (grain_bounces >= GRAIN_BOUNCES) {
				i = DEPTH;
				continue;
			}
		}
#endif

		if (i + 1 >= DEPTH) {
			i = DEPTH;
			continue;
		}

		tangent_basis nbasis   = create_basis(n);
		float3        tangent  = nbasis.tangent;
		float3        binormal = nbasis.binormal;

		float f = rnd(px, sample_index, dim_base + DIM_SELECT2, cache, frame);
		float u1 = rnd(px, sample_index, dim_base + DIM_DIR, cache, frame);
		float u2 = rnd(px, sample_index, dim_base + DIM_DIR + 1, cache, frame);

		float next_ndoth = 0.0;
		float next_ndotl = 0.0;
		if (f < specular_chance) {
			float3 v_local = float3(dot(wo, tangent), dot(wo, binormal), ndotv);
			float3 h_local = sample_ggx_vndf(v_local, alpha, u1, u2);
			float3 l_local = reflect(-v_local, h_local);
			if (l_local.z <= 0.0) {
				i = DEPTH;
				continue;
			}
			rd         = tangent * l_local.x + binormal * l_local.y + n * l_local.z;
			next_ndoth = max(h_local.z, 0.0);
			next_ndotl = l_local.z;

			float lambda_l   = smith_lambda(l_local.z, alpha2);
			float g2_over_g1 = (1.0 + lambda_v) / (1.0 + lambda_v + lambda_l);
			throughput *= f_schlick(f0, max(dot(v_local, h_local), 0.0)) * (g2_over_g1 / specular_chance);
		}
		else {
			rd         = cos_weighted_direction(tangent, binormal, n, u1, u2);
			next_ndotl = sqrt(max(0.0, 1.0 - u1));
			float3 h   = normalize(wo + rd);
			next_ndoth = max(dot(n, h), 0.0);
			throughput *= diffuse_weight / (1.0 - specular_chance);
		}

		if (dot(rd, ng) <= 0.0) {
			i = DEPTH;
			continue;
		}
		if (max(max(throughput.r, throughput.g), throughput.b) <= 0.0) {
			i = DEPTH;
			continue;
		}

#ifdef _ROULETTE
		scatters += 1;
		if (scatters == 1) {
			float p_rr1 = clamp(sqrt(max(max(throughput.r, throughput.g), throughput.b)), 0.25, 1.0);
			if (p_rr1 < 1.0) {
				float u_rr1;
#ifdef _SUBSURFACE
				if (medium_depth > 0) {
					u_rr1 = warp_rr_u(px, sample_index, i + 577, frame);
				}
				else {
					u_rr1 = rnd(px, sample_index, dim_base + DIM_RR, cache, frame);
				}
#else
				u_rr1 = rnd(px, sample_index, dim_base + DIM_RR, cache, frame);
#endif
				if (u_rr1 > p_rr1) {
					i = DEPTH;
					continue;
				}
				throughput *= (1.0 / p_rr1);
			}
		}
		else if (scatters >= rr_start) {
			float u_rr = warp_rr_u(px, sample_index, i + 1, frame);
			if (scatters == rr_start) {
#ifdef _SUBSURFACE
				if (medium_depth == 0) {
					u_rr = rnd(px, sample_index, dim_base + DIM_PER_BOUNCE + DIM_RR, cache, frame);
				}
#else
				u_rr = rnd(px, sample_index, dim_base + DIM_PER_BOUNCE + DIM_RR, cache, frame);
#endif
			}
			float rr = roulette(throughput, u_rr);
			if (rr == 0.0) {
				i = DEPTH;
				continue;
			}
			throughput *= rr;
		}
#endif

		ro = offset_ray(hit, ng, rd);

#ifdef _ENV_SAMPLING
		bsdf_pdf = bsdf_pdf_from_ndoth(next_ndoth, next_ndotl, ndotv, alpha2, lambda_v, specular_chance);
#endif
		i += 1;
	}
	return accum;
}
#endif


#[compute, threads(8, 8, 1)]
void raytrace() {
	uint3 id  = dispatch_thread_id();
	uint2 dim = texture_size(render_target);
	// 2D super-tile workgroup swizzle (16x16 workgroups = 128x128 px) for L2 texture cache locality
	uint  gx      = id.x >> uint(3);
	uint  gy      = id.y >> uint(3);
	uint  gw      = (dim.x + uint(7)) >> uint(3);
	uint  gh      = (dim.y + uint(7)) >> uint(3);
	uint  lin     = gy * gw + gx;
	uint  ts      = uint(16);
	uint  band_id = lin / (gw * ts);
	uint  band_h  = min(ts, gh - band_id * ts);
	uint  in_band = lin - band_id * (gw * ts);
	uint  tile_x  = in_band / (ts * band_h);
	uint  in_tile = in_band - tile_x * (ts * band_h);
	uint  tile_w  = min(ts, gw - tile_x * ts);
	uint  ly_g    = in_tile / tile_w;
	uint  lx_g    = in_tile - ly_g * tile_w;
	uint  ngx     = tile_x * ts + lx_g;
	uint  ngy     = band_id * ts + ly_g;
	uint2 px      = uint2((ngx << uint(3)) | (id.x & uint(7)), (ngy << uint(3)) | (id.y & uint(7)));
	if (px.x >= dim.x || px.y >= dim.y) {
		return;
	}

	int           frame = int(constant_buffer.eye.w);
	sampler_cache cache = init_sampler(px, frame);

	int total_samples = SAMPLES;
	int base_sample   = frame * SAMPLES;
#ifdef _FULL
#ifdef _VOLUMES
	// Interactive first-frame sample budget for volumes (timeline playback & camera motion); frame > 0 accumulates at full SAMPLES
	if (SAMPLES > 8 && constant_buffer.params1.y > 0.0) {
		int first_samples = 8;
		if (frame == 0) {
			total_samples = first_samples;
			base_sample   = 0;
		}
		else {
			base_sample = first_samples + (frame - 1) * SAMPLES;
		}
	}
#endif
#endif

	// Path-splitting at primary hit amortizes primary ray + texture reads across subpaths
	int split = 1;
	if (total_samples >= 64) {
		split = 8;
	}
	else if (total_samples >= 32) {
		split = 4;
	}
	else if (total_samples >= 8) {
		split = 2;
	}

#ifdef _DOF
	if (lens_focus().w > 0.0) {
		split = 1;
	}
#endif
#ifdef _VOLUMES
	if (constant_buffer.params1.y > 0.0 || constant_buffer.params1.x != 0.0) {
		split = 1;
	}
#endif
#ifdef _FOG
	if (constant_buffer.params2.w > 0.0) {
		split = 1;
	}
#endif
#ifdef _GRAINS
	if ((int(constant_buffer.params0.w) >> 1) != 0) {
		split = 1;
	}
#endif

	int primary_base = base_sample / split;

	float3 accum = trace_samples(px, dim, base_sample, total_samples, primary_base, split, cache, frame);

	accum        = accum / float(total_samples);
	float3 color = accum;
	if (frame > 0) {
		float4 target = render_target[px];
		float  a      = float(total_samples) / float(base_sample + total_samples);
		color         = lerp(target.xyz, accum, a);
	}

	render_target[px] = float4(color, 1.0);
}
