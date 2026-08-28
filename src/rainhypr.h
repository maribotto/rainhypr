/*
 * rainhypr - shared types and configuration.
 *
 * There are two drawing backends: CPU (cairo plus a custom blitter, in
 * rainhypr.c) and GPU (EGL and OpenGL ES 2, in gpu.c). Both read the same
 * drops.
 */

#ifndef RAINHYPR_H
#define RAINHYPR_H

#include <stdbool.h>
#include <stdint.h>

#include <cairo.h>
#include <wayland-client.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-foreign-toplevel-management-unstable-v1-client-protocol.h"

#define MAX_SPLASHES 512
#define BUFFER_COUNT 2

/* How many outputs can have an fps-limit timer in the poll set at once. */
#define MAX_TIMER_FDS 16

/*
 * Drops are quantised into depth buckets. Each bucket is drawn once into a
 * finished image (a sprite) that is copied to the screen at integer offsets,
 * so a frame costs NBUCKETS cairo strokes instead of hundreds.
 */
#define NBUCKETS 16

/*
 * Damage strategy. Small areas are cheap for us to draw, but merging hundreds
 * of them costs the compositor more than one full-screen area does, so the
 * best choice depends on the compositor. Tiles are a compromise.
 */
#define DAMAGE_FULL  0
#define DAMAGE_TILES 1
#define DAMAGE_RECTS 2
#define TILE_PX 256

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

struct config {
	int drops;              /* 0 = derive from output size */
	double density;         /* drops per megapixel when drops == 0 */
	double speed;           /* speed multiplier */
	double wind;            /* steady wind, -1..1 (slant) */
	double gust;            /* gust strength */
	double alpha;           /* opacity multiplier */
	double r, g, b;         /* drop colour */
	int fps;                /* 0 = output refresh rate */
	uint32_t layer;         /* zwlr_layer_shell_v1 layer */
	bool snow;              /* snowflakes instead of raindrops */
	bool splash;            /* splashes along the bottom edge */
	int damage;             /* DAMAGE_* */
	int scale;              /* 0 = output scale */
	bool gpu;               /* draw with OpenGL ES instead of shm */
	bool pause_fullscreen;  /* stop drawing under a fullscreen window */
	bool tray;              /* offer a tray icon to switch the rain */
	const char *output_name;/* restrict to this output, NULL = all */
};

/* ------------------------------------------------------------------ */
/* State                                                               */
/* ------------------------------------------------------------------ */

struct drop {
	double x, y;      /* head position, logical pixels */
	double vx, vy;    /* velocity, px/s */
	double z;         /* depth 0..1, 1 = nearest (bucket midpoint) */
	int bucket;       /* depth bucket -> sprite */

	/* Snow only: a flake drifts sideways on its own sine instead of
	 * falling straight, which is most of what makes it read as snow. */
	double phase;     /* where in that sine it starts */
	double sway;      /* amplitude, px/s */
	double swayr;     /* rate, rad/s */
};

/* One depth bucket rendered ahead of time. */
struct sprite {
	cairo_surface_t *cs;
	uint32_t *px;     /* premultiplied ARGB32 */
	int stride32;     /* row length in 32-bit words */
	int w, h;
	int hx, hy;       /* head position within the sprite */
};

struct rect {
	int x, y, w, h;   /* buffer pixels */
};

struct rectlist {
	struct rect *v;
	int n, cap;
};

struct splash {
	double x, y;
	double r, max_r;
	double life;      /* 1 -> 0 */
	double decay;
	bool alive;
};

struct buffer {
	struct wl_buffer *wl_buffer;
	void *data;
	size_t size;
	int width, height;
	int stride32;
	cairo_surface_t *cairo_surface;
	struct rectlist dirty;   /* what was drawn into this buffer last time */
	bool busy;
};

struct output {
	struct wl_list link;
	struct wl_output *wl_output;
	uint32_t global_name;
	char *name;
	int32_t scale;
	struct surface *surface;
};

/* How many outputs one window is tracked on; more than this and it counts as
 * covering every output it was last seen on. */
#define TOPLEVEL_MAX_OUTPUTS 4

/*
 * A window as reported by the foreign toplevel protocol. Only used to notice
 * that something went fullscreen on top of us. State arrives in batches, so
 * fullscreen/minimized are collected and applied on the done event.
 */
struct toplevel {
	struct wl_list link;
	struct zwlr_foreign_toplevel_handle_v1 *handle;
	struct wl_output *outputs[TOPLEVEL_MAX_OUTPUTS];
	int noutputs;
	bool fullscreen;
	bool minimized;
	bool activated;
	bool next_fullscreen;
	bool next_minimized;
	bool next_activated;
};

struct gpu_surface;

struct surface {
	struct output *output;
	struct wl_surface *wl_surface;
	struct zwlr_layer_surface_v1 *layer_surface;
	struct wl_callback *frame_callback;

	int width, height;      /* logical pixels */
	int32_t scale;
	bool configured;
	bool needs_realloc;

	struct buffer buffers[BUFFER_COUNT];
	struct gpu_surface *gpu;   /* GPU mode: EGL window and surface */
	bool gpu_drawn;            /* GPU mode: first frame has been drawn */

	struct drop *drops;
	int drop_count;
	struct splash splashes[MAX_SPLASHES];

	uint8_t *tiles;         /* DAMAGE_TILES: which tiles are dirty */
	int tiles_x, tiles_y;

	struct buffer *prev_buf;/* what the compositor shows now (for damage) */
	bool damage_all;        /* resize and friends: mark the whole surface */

	uint32_t last_time;     /* ms, from the frame callback */
	double clock;           /* elapsed seconds (wind phase) */
	double render_acc;      /* accumulator for the fps limit */
	int timer_fd;           /* fps limit: waits out the skipped frames */
	bool paused;            /* a fullscreen window covers this output */
};

struct state {
	struct wl_display *display;
	struct wl_registry *registry;
	struct wl_compositor *compositor;
	struct wl_shm *shm;
	struct zwlr_layer_shell_v1 *layer_shell;
	struct zwlr_foreign_toplevel_manager_v1 *toplevel_manager;
	uint32_t compositor_version;
	struct wl_list outputs;
	struct wl_list toplevels;
	bool running;
	bool rain_on;           /* the tray toggle; false = surfaces stay blank */
};

extern struct config cfg;
extern struct state state;

/* Drop dimensions as a function of depth (logical pixels). */
double bucket_z(int b);
double drop_len(double z);
double drop_width(double z);
double drop_alpha(double z);
double wind_at(double t);

/* ------------------------------------------------------------------ */
/* GPU backend (gpu.c). All of these fail gracefully if EGL is absent.  */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Tray icon (tray.c). Everything is a no-op without libsystemd.       */
/* ------------------------------------------------------------------ */

bool tray_init(void);
void tray_fini(void);
int tray_fd(void);        /* -1 when there is no tray */
short tray_events(void);  /* poll events the bus wants */
void tray_dispatch(void);
void tray_update(void);   /* the icon changed, tell the host */

/* Implemented in rainhypr.c; the tray drives the rain through these. */
void rain_set_enabled(bool on);
bool rain_enabled(void);
void rain_set_snow(bool on);
bool rain_snow(void);
void rain_quit(void);

/* A snowflake, drawn the same way by both backends (rainhypr.c). */
void draw_flake(cairo_t *cr, double x, double y, double diam, double a);

bool gpu_init(struct wl_display *display);
void gpu_fini(void);
bool gpu_surface_init(struct surface *s);
void gpu_surface_fini(struct surface *s);
void gpu_surface_resize(struct surface *s);
void gpu_invalidate_atlas(void);
bool gpu_render(struct surface *s);
bool gpu_clear(struct surface *s);

#endif /* RAINHYPR_H */
