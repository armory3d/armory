#pragma once

#include <iron_array.h>
#include <iron_math.h>

typedef struct {
	float pos_a_x;
	float pos_a_y;
	float pos_a_z;
	float nor_x;
	float nor_y;
	float nor_z;
} physics_pair_t;

typedef struct physics_pair_t_array {
	physics_pair_t **buffer;
	size_t           length;
	size_t           capacity;
} physics_pair_t_array_t;

typedef enum {
	PHYSICS_SHAPE_BOX       = 0,
	PHYSICS_SHAPE_SPHERE    = 1,
	PHYSICS_SHAPE_TERRAIN   = 2,
	PHYSICS_SHAPE_MESH      = 3,
	PHYSICS_SHAPE_WIND      = 4,
	PHYSICS_SHAPE_ATTRACTOR = 5,
	PHYSICS_SHAPE_DOMAIN    = 6,
} physics_shape_t;

typedef struct {
	vec4_t vel;
	void  *body;
} physics_hit_t;

typedef struct {
	float *heights;
	int    res_x;
	int    res_y;
	float  min_x;
	float  min_y;
	float  size_x;
	float  size_y;
} physics_heightfield_t;

struct object;

typedef struct physics_body {
	void           *_body;
	physics_shape_t shape;
	float           mass;
	float           dimx;
	float           dimy;
	float           dimz;
	vec4_t          offset;
	struct object  *obj;
} physics_body_t;

void                    physics_world_create();
void                    physics_world_destroy();
void                    physics_world_update();
void                    physics_world_step(float dt);
physics_pair_t         *physics_world_get_contact(void *body);
physics_pair_t_array_t *physics_get_contact_pairs(physics_body_t *body);

physics_body_t *physics_body_create(struct object *obj, physics_shape_t shape, float mass);
void            physics_body_set_mass(physics_body_t *body, float mass);
void            physics_body_set_dim(physics_body_t *body, float dimx, float dimy, float dimz);
void            physics_body_apply_impulse(void *body, vec4_t impulse);
void            physics_body_get_pos(void *body, vec4_t *pos);
void            physics_body_get_rot(void *body, quat_t *rot);
void            physics_body_get_velocity(void *body, vec4_t *vel);
void            physics_body_set_velocity(void *body, float x, float y, float z);
void            physics_body_sync_transform(physics_body_t *body);
void            physics_body_move(physics_body_t *body, float dt);
void            physics_body_set_rotation(physics_body_t *body, quat_t rot);
void            physics_body_update(physics_body_t *body);
void            physics_body_remove(physics_body_t *body);
float           physics_body_get_speed(physics_body_t *body);
int             physics_terrain_raycast(vec4_t origin, vec4_t dir, vec4_t *hit);
int             physics_box_raycast(vec4_t origin, vec4_t dir, float max_dist, vec4_t *hit);
void            physics_set_friction(float v);
void            physics_set_bounciness(float v);
void            physics_set_gravity(float x, float y, float z);
vec4_t          physics_get_gravity();
int             physics_collide_point(vec4_t *pos, float radius, physics_hit_t *hit);
void            physics_body_apply_impulse_at(void *body, vec4_t impulse, vec4_t point);
vec4_t          physics_body_velocity_at(void *body, vec4_t point);
float           physics_body_give(void *body, vec4_t point, vec4_t n); // Inverse mass along n at point
int             physics_collider_version();
vec4_t          physics_field_force(vec4_t p);
vec4_t          physics_field_wind(vec4_t p);
int             physics_field_any(int wind);

// iron_physics_sim.c
typedef enum {
	PHYSICS_MATERIAL_LIQUID = 0,
	PHYSICS_MATERIAL_JELLY  = 1,
	PHYSICS_MATERIAL_SAND   = 2,
} physics_material_t;

typedef struct physics_sim {
	int   nx;
	int   ny;
	int   nz;
	float cell;
	float min[3]; // Corner of the domain, cell centers are at min + (index + 0.5) * cell

	float         *vel[3];
	float         *mass[3]; // Liquid mass on the faces, a full cell is 1
	float        **density;
	float        **flame; // Per gas, NULL for smoke: burns into heat and soot
	int            gas_count;
	unsigned int  *emitter;
	int            emitter_dirty;
	float          emitter_vel[32 * 3];
	unsigned char *solid_base; // Colliders, with their velocity and body
	float         *solid_base_vel;
	void         **solid_base_body;
	float         *obstacles;
	int            obstacle_count;
	int            collider_version;

	// Particles
	float         *pos; // xyz per particle
	unsigned char *material;
	unsigned char *owner;
	int            count;
	int            cap;

	float    buoyancy;       // Upward acceleration of hot gas
	float    dissipation;    // Gas density fade per second
	float    cooling;        // Temperature fade per second
	float    burn;           // Flame burned per second
	float    soot;           // Smoke left by the burned flame
	float    heat;           // Temperature released by the burned flame
	float    vorticity;      // Strength of the small swirls in the air
	float    viscosity;      // Liquid, 0 - 1
	float    stiffness[256]; // Solids
	unsigned seed;

	void *gpu;      // Steps on the gpu, see the end of iron_physics_sim.c
	int   failed;   // The gpu has no room or no kernels for it, the sim does not step
	int   read_vel; // Read velocity field back even for pure smoke (for hair/cloth coupling)
} physics_sim_t;

physics_sim_t *physics_sim_create(int nx, int ny, int nz, float cell, float *min);
void           physics_sim_destroy(physics_sim_t *s);
void           physics_sim_add_particle(physics_sim_t *s, float x, float y, float z, int material, int owner);
int            physics_sim_add_gas(physics_sim_t *s);
int            physics_sim_add_fire(physics_sim_t *s);
void           physics_sim_step(physics_sim_t *s, float dt, unsigned emit);
int            physics_sim_sample(physics_sim_t *s, vec4_t p, vec4_t *vel, float *liquid);
float *physics_sim_particle_field(float *pos, int count, float spacing, float voxel, int max_res, int *nx, int *ny, int *nz, float *min, float *out_voxel);

// iron_physics_cloth.c
typedef struct physics_cloth {
	float *pos;    // xyz per particle
	float *origin; // xyz per particle, the input shape
	float *prev;
	float *vel;      // xyz per particle
	float *inv_mass; // 1 per particle, 0 pins it in place
	int    count;
	int   *pairs;
	float *rest; // Length of each constraint
	float *lambda;
	int    constraint_count;
	int    stretch_count;
	int   *tris; // Three particles per triangle, for the wind
	int    tri_count;
	float  stretch_compliance; // Softness of the edges, 0 is rigid
	float  bend_compliance;    // Softness of the folds
	float  damping;            // Velocity lost per second, 0 - 1
	float  thickness;          // Distance kept from colliders
	float  mass;
	int (*collide)(vec4_t *pos, float radius, physics_hit_t *hit);
} physics_cloth_t;

physics_cloth_t *physics_cloth_create(float *pos, int count, unsigned int *ind, int index_count);
void             physics_cloth_destroy(physics_cloth_t *c);
void             physics_cloth_step(physics_cloth_t *c, float dt, struct physics_sim *grid);

// iron_physics_ocean.c
#define PHYSICS_OCEAN_MAX_BODIES 64

typedef struct physics_ocean {
	int   res;      // FFT & shade texture resolution (64, 128, 256)
	int   wake_res; // Interactive wake PDE resolution (128)
	int   phys_res; // CPU readback resolution for mesh & buoyancy (min(res, 128))
	float min_x;
	float min_y;
	float size_x;
	float size_y;
	float base_z;

	float    patch_size;
	float    wind_speed;
	float    wind_dir_x;
	float    wind_dir_y;
	float    amplitude;
	float    choppiness;
	float    alignment;
	float    damping;
	float    foam_scale;
	float    wake_strength;
	float    buoyancy; // Water density in Armory mass/volume units
	float    shore_depth;
	unsigned seed;

	float  time;
	float  last_dt;
	float *disp;      // phys_res * phys_res * 4: Dx, Dy, Dz+eta, vz+veta
	float *prev_disp; // Previous frame Dx, Dy for horizontal orbital velocity
	float *depth;     // wake_res * wake_res static depth below base_z
	int    has_depth;
	int    collider_version;
	int    h0_dirty;
	int    wake_cur;

	float body_rows[PHYSICS_OCEAN_MAX_BODIES * 16]; // 4 RGBA128 rows per body
	int   body_count;

	void *gpu;
	int   failed;
} physics_ocean_t;

struct gpu_texture;

physics_ocean_t    *physics_ocean_create(int res, float min_x, float min_y, float size_x, float size_y, float base_z);
void                physics_ocean_destroy(physics_ocean_t *o);
void                physics_ocean_reset_bodies(physics_ocean_t *o);
void                physics_ocean_add_body(physics_ocean_t *o, vec4_t pos, vec4_t half, quat_t rot, vec4_t vel, int is_box);
void                physics_ocean_step(physics_ocean_t *o, float dt, float time);
void                physics_ocean_get_wake(physics_ocean_t *o, int16_t *out_eta_foam);
void                physics_ocean_show(physics_ocean_t *o, float time, const int16_t *wake_eta_foam);
int                 physics_ocean_sample(physics_ocean_t *o, float x, float y, vec4_t *disp, vec4_t *vel);
struct gpu_texture *physics_ocean_shade_texture(physics_ocean_t *o);

void             physics_set_ocean(physics_ocean_t *o);
physics_ocean_t *physics_get_ocean(void);
int              physics_collect_ocean_bodies(float *out_rows, int max_bodies);
int              physics_static_depth(float x, float y, float base_z, float *out_depth);
int              physics_collect_rigid_bodies(float *out_rows, void **out_bodies, int max_bodies);
int              physics_collect_fields(float *out_rows, int max_fields);
int              physics_has_static_surface(void *ignore_body);
void             physics_foreach_static_tri(void *ignore_body, void (*cb)(const float a[3], const float b[3], const float c[3], void *ctx), void *ctx);
int              physics_sample_terrain_z(float x, float y, float *out_z);

// iron_physics_hair.c
#define PHYSICS_HAIR_MAX_BODIES    512
#define PHYSICS_HAIR_MAX_FIELDS    32
#define PHYSICS_HAIR_SDF_RES       48
#define PHYSICS_HAIR_WORLD_SDF_RES 36

typedef struct physics_hair {
	int    strand_count;
	int    verts_per_strand; // segments + 1
	int    total_verts;
	float *pos;      // total_verts * 3: world positions (read back per frame)
	float *vel;      // total_verts * 3: world velocities (for sim_grid obstacles)
	float *rest_seg; // total_verts * 3: rest segment vector in root-local frame
	float *roots;    // strand_count * 16: prev_pos3, seg_len, curr_pos3, frame_dt, prev_quat4, curr_quat4

	float stiffness;
	float damping;
	float friction;
	float thickness;
	float volume;
	float adhesion;
	float drag;
	float mass; // Per particle mass for two-way impulse feedback
	float sim_time;
	float max_len;

	// Local-space scalp SDF (built once from pre-hair input mesh)
	float *scalp_sdf; // SDF_RES^3 * 4: dist, nx, ny, nz
	float  scalp_min[3];
	float  scalp_inv_cell;
	int    has_scalp_sdf;
	mat4_t scalp_inv_world;
	mat4_t scalp_world;
	mat4_t scalp_prev_world;
	int    has_scalp_prev;
	void  *ignore_body; // Skip self mesh collider if present on host object

	// World-space static mesh/terrain SDF (rebuilt only when colliders change)
	float *world_sdf;
	float  world_min[3];
	float  world_inv_cell;
	int    has_world_sdf;
	int    collider_version;

	// Extra transient collision spheres per frame (e.g. fracture chunks)
	float *extra_spheres; // count * 7: pos3, radius, vel3
	int    extra_count;
	int    extra_cap;

	void *gpu;
	int   failed;
} physics_hair_t;

physics_hair_t *physics_hair_create(int strand_count, int verts_per_strand);
void            physics_hair_destroy(physics_hair_t *h);
void            physics_hair_build_scalp_sdf(physics_hair_t *h, const float *pos, int vertex_count, const unsigned int *ind, int index_count);
int             physics_hair_sample_scalp_sdf(const physics_hair_t *h, const float local_pos[3], float max_d, float out_dist_nor[4]);
int             physics_hair_sample_world_sdf(const physics_hair_t *h, const float world_pos[3], float max_d, float out_dist_nor[4]);
void            physics_hair_set_roots(physics_hair_t *h, const float *root_pos, const float *root_quat, float frame_dt, int reset);
void            physics_hair_reset_extra_spheres(physics_hair_t *h);
void            physics_hair_add_extra_sphere(physics_hair_t *h, vec4_t pos, float radius, vec4_t vel);
void            physics_hair_step(physics_hair_t *h, float dt, struct physics_sim *grid);
void            physics_hair_settle(physics_hair_t *h, float dt, int max_frames);
