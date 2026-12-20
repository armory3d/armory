#include "functions.h"

extern void (*config_on_create_default)(config_t *);

static void editor_config_default(config_t *c) {
	c->header_pinned = false;
	c->tools         = TOOLS_OBJECT;
	c->viewport_mode = VIEWPORT_MODE_PATH_TRACE;

	i32 status_h = floorf((c->large_asset_previews ? 283 : 243) * c->window_scale);
	i32 nodes_w  = floorf((c->window_w - floorf(36 * c->window_scale)) * 0.515);
	i32 nodes_h  = floorf((c->window_h - status_h) / 2.0);

	// Split: {-1, vertical, fixed, size, collapsed, role, a, b}
	// Leaf:  {count, active, tab_ids...} (+1000 = closed)
	i32 layout[] = {
	    -1,
	    1,
	    2,
	    status_h,
	    0,
	    DOCK_ROLE_STATUS,
	    -1,
	    0,
	    2,
	    nodes_w,
	    0,
	    DOCK_ROLE_VIEWS,
	    1,
	    0,
	    TAB_VIEW3D,
	    -1,
	    1,
	    2,
	    nodes_h,
	    0,
	    DOCK_ROLE_VIEWS_INNER,
	    1,
	    0,
	    TAB_VIEW2D + 1000,
	    1,
	    0,
	    TAB_NODES + 1000,
	    -1,
	    0,
	    0,
	    5000,
	    0,
	    DOCK_ROLE_NONE,
	    10,
	    0,
	    TAB_TIMELINE,
	    TAB_BROWSER,
	    TAB_TEXTURES,
	    TAB_FONTS,
	    TAB_SOUNDS,
	    TAB_SWATCHES,
	    TAB_PLUGINS,
	    TAB_SCRIPTS,
	    TAB_CONSOLE,
	    TAB_DEBUG + 1000,
	    -1,
	    0,
	    0,
	    5000,
	    0,
	    DOCK_ROLE_NONE,
	    2,
	    0,
	    TAB_MATERIALS,
	    TAB_BRUSHES + 1000,
	    2,
	    0,
	    TAB_MESHES,
	    TAB_LAYERS + 1000,
	};
	c->layout_tabs = i32_array_create_from_raw(layout, sizeof(layout) / sizeof(layout[0]));
}

void editor_init() {
	config_on_create_default = editor_config_default;
}
