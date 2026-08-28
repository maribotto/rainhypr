/*
 * rainhypr - a rain animation over the wallpaper on Wayland (wlr-layer-shell).
 *
 * Creates a transparent layer surface on every output in the "bottom" layer,
 * that is, above the wallpaper but below all windows. The surface accepts
 * neither pointer nor keyboard input, so the desktop behaves normally.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>


#include "rainhypr.h"

struct config cfg = {
	.drops = 0,
	.density = 400.0,
	.speed = 1.15,
	.wind = 0.12,
	.gust = 0.35,
	.alpha = 1.0,
	.r = 0.72, .g = 0.82, .b = 0.95,
	.fps = 0,
	.layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
	.snow = false,
	.splash = true,
	.damage = DAMAGE_FULL,
	.scale = 0,
	.gpu = true,
	.pause_fullscreen = true,
	.tray = true,
	.output_name = NULL,
};

struct state state = { .running = true, .rain_on = true };

/* What the command line asked for: --snow clears cfg.splash, and switching
 * back to rain from the tray has to know what to restore. */
static bool splash_wanted = true;


/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static double frand(void)
{
	return (double)random() / ((double)RAND_MAX + 1.0);
}

static double frange(double lo, double hi)
{
	return lo + frand() * (hi - lo);
}

/*
 * libwayland retries poll() after EINTR, so merely setting a flag in the
 * handler never wakes the loop. A self-pipe shows up in poll() as an ordinary
 * event instead.
 */
static int sig_pipe[2] = { -1, -1 };

static void on_signal(int sig)
{
	(void)sig;
	char c = 1;
	ssize_t n = write(sig_pipe[1], &c, 1);
	(void)n;   /* async-signal-safe; nothing to do about a failure here */
}

/* Instantaneous wind: a constant plus two sine waves at different rates. */
double wind_at(double t)
{
	return cfg.wind + cfg.gust * (0.62 * sin(t * 0.21) +
	                              0.38 * sin(t * 0.53 + 1.7));
}

/* ------------------------------------------------------------------ */
/* Dirty region list                                                   */
/* ------------------------------------------------------------------ */

static void rectlist_reset(struct rectlist *rl)
{
	rl->n = 0;
}

static void rectlist_free(struct rectlist *rl)
{
	free(rl->v);
	rl->v = NULL;
	rl->n = rl->cap = 0;
}

static void rectlist_add(struct rectlist *rl, int x, int y, int w, int h)
{
	if (w <= 0 || h <= 0)
		return;
	if (rl->n == rl->cap) {
		int cap = rl->cap ? rl->cap * 2 : 256;
		struct rect *v = realloc(rl->v, (size_t)cap * sizeof(*v));
		if (!v)
			return;   /* drop the region; the next resize cleans up */
		rl->v = v;
		rl->cap = cap;
	}
	rl->v[rl->n++] = (struct rect){ x, y, w, h };
}

/* ------------------------------------------------------------------ */
/* Drop dimensions and sprites                                         */
/* ------------------------------------------------------------------ */

double bucket_z(int b)
{
	return ((double)b + 0.5) / NBUCKETS;
}

/*
 * For rain these are the length and width of a streak. For snow a flake is
 * round, so the "length" is its diameter and the width follows it; the rest
 * of the code then needs no special case for the sprite's extent.
 */
double drop_len(double z)
{
	if (cfg.snow)
		return (2.6 + 8.4 * z) * (0.85 + 0.15 * cfg.speed);
	return (10.0 + 46.0 * z) * (0.7 + 0.3 * cfg.speed);
}

double drop_width(double z)
{
	return cfg.snow ? drop_len(z) : 0.55 + 1.7 * z;
}

/* Flakes are opaque bodies rather than smears of light, so the near ones do
 * not fade out the way a fast drop does. */
double drop_alpha(double z)
{
	if (cfg.snow)
		return (0.30 + 0.55 * z) * cfg.alpha;
	return (0.12 + 0.55 * z) * cfg.alpha;
}

/*
 * A flake: a soft round dot. The edge fades out rather than ending on a hard
 * circle, which keeps it from looking like a bullet hole at small sizes and
 * hides the resampling when the GPU scales the atlas down.
 */
void draw_flake(cairo_t *cr, double x, double y, double diam, double a)
{
	double r = fmax(0.5, diam * 0.5);
	cairo_pattern_t *p = cairo_pattern_create_radial(x, y, 0.0, x, y, r);
	cairo_pattern_add_color_stop_rgba(p, 0.0,  cfg.r, cfg.g, cfg.b, a);
	cairo_pattern_add_color_stop_rgba(p, 0.55, cfg.r, cfg.g, cfg.b, a * 0.88);
	cairo_pattern_add_color_stop_rgba(p, 1.0,  cfg.r, cfg.g, cfg.b, 0.0);
	cairo_set_source(cr, p);
	cairo_arc(cr, x, y, r, 0.0, 2.0 * M_PI);
	cairo_fill(cr);
	cairo_pattern_destroy(p);
}

static struct sprite sprites[NBUCKETS];
static double sprite_dirx = 2.0;   /* impossible value = not built yet */
static int32_t sprite_scale;

static void sprites_free(void)
{
	for (int i = 0; i < NBUCKETS; i++) {
		if (sprites[i].cs)
			cairo_surface_destroy(sprites[i].cs);
		memset(&sprites[i], 0, sizeof(sprites[i]));
	}
	sprite_dirx = 2.0;
}

/*
 * Renders each depth bucket into its own small image at the given slant. All
 * drops share one angle, since horizontal velocity is always the same
 * fraction of vertical velocity, so one sprite per bucket is enough.
 */
static void sprites_build(double dirx, double diry, int32_t scale)
{
	sprites_free();

	for (int b = 0; b < NBUCKETS; b++) {
		double z = bucket_z(b);
		double L = drop_len(z) * scale;
		double W = fmax(1.0, drop_width(z) * scale);
		double a = drop_alpha(z);

		/* A flake has no tail: the sprite is a square centred on it. */
		double tx = cfg.snow ? 0.0 : -dirx * L;
		double ty = cfg.snow ? 0.0 : -diry * L;
		double pad = W * 0.5 + 1.0;
		double x0 = fmin(0.0, tx) - pad, x1 = fmax(0.0, tx) + pad;
		double y0 = fmin(0.0, ty) - pad, y1 = fmax(0.0, ty) + pad;

		struct sprite *sp = &sprites[b];
		sp->w = (int)ceil(x1) - (int)floor(x0);
		sp->h = (int)ceil(y1) - (int)floor(y0);
		sp->hx = -(int)floor(x0);
		sp->hy = -(int)floor(y0);

		sp->cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sp->w, sp->h);
		cairo_t *cr = cairo_create(sp->cs);
		cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
		cairo_set_source_rgba(cr, 0, 0, 0, 0);
		cairo_paint(cr);

		cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

		if (cfg.snow) {
			draw_flake(cr, sp->hx, sp->hy, L, a);
			cairo_destroy(cr);
			goto done;
		}

		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
		cairo_set_line_width(cr, W);

		cairo_pattern_t *p = cairo_pattern_create_linear(
			sp->hx + tx, sp->hy + ty, sp->hx, sp->hy);
		cairo_pattern_add_color_stop_rgba(p, 0.0, cfg.r, cfg.g, cfg.b, 0.0);
		cairo_pattern_add_color_stop_rgba(p, 0.6, cfg.r, cfg.g, cfg.b, a * 0.45);
		cairo_pattern_add_color_stop_rgba(p, 1.0, cfg.r, cfg.g, cfg.b, a);
		cairo_set_source(cr, p);
		cairo_move_to(cr, sp->hx + tx, sp->hy + ty);
		cairo_line_to(cr, sp->hx, sp->hy);
		cairo_stroke(cr);
		cairo_pattern_destroy(p);
		cairo_destroy(cr);

done:
		cairo_surface_flush(sp->cs);
		sp->px = (uint32_t *)cairo_image_surface_get_data(sp->cs);
		sp->stride32 = cairo_image_surface_get_stride(sp->cs) / 4;
	}

	sprite_dirx = dirx;
	sprite_scale = scale;
}

/* Premultiplied ARGB32 "over" blend. */
static inline uint32_t blend_over(uint32_t s, uint32_t d)
{
	uint32_t ia = 255u - (s >> 24);
	uint32_t rb = (d & 0x00ff00ffu) * ia;
	rb = ((rb + ((rb >> 8) & 0x00ff00ffu) + 0x00800080u) >> 8) & 0x00ff00ffu;
	uint32_t ag = ((d >> 8) & 0x00ff00ffu) * ia;
	ag = ((ag + ((ag >> 8) & 0x00ff00ffu) + 0x00800080u) >> 8) & 0x00ff00ffu;
	return s + rb + (ag << 8);
}

/* Copies a sprite into the buffer at (dx, dy) and records the dirty area. */
static void blit_sprite(struct buffer *buf, const struct sprite *sp,
                        int dx, int dy, struct rectlist *dirty)
{
	int sx = 0, sy = 0;
	int w = sp->w, h = sp->h;

	if (dx < 0) { sx = -dx; w += dx; dx = 0; }
	if (dy < 0) { sy = -dy; h += dy; dy = 0; }
	if (dx + w > buf->width)  w = buf->width - dx;
	if (dy + h > buf->height) h = buf->height - dy;
	if (w <= 0 || h <= 0)
		return;

	const uint32_t *src = sp->px + (size_t)sy * sp->stride32 + sx;
	uint32_t *dst = (uint32_t *)buf->data + (size_t)dy * buf->stride32 + dx;

	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			uint32_t s = src[x];
			if (!s)
				continue;              /* fully transparent */
			if (s >= 0xff000000u)
				dst[x] = s;            /* fully opaque */
			else
				dst[x] = blend_over(s, dst[x]);
		}
		src += sp->stride32;
		dst += buf->stride32;
	}

	rectlist_add(dirty, dx, dy, w, h);
}

/* ------------------------------------------------------------------ */
/* Drops                                                               */
/* ------------------------------------------------------------------ */

/* Sideways speed the wind drives a flake to, at full wind. Unlike rain this
 * is not a fraction of the fall speed - a flake barely falls at all. */
static double snow_wind_vx(double z)
{
	return 55.0 + 110.0 * z;
}

static void drop_spawn(struct drop *d, const struct surface *s, bool anywhere)
{
	int b = (int)(pow(frand(), 0.7) * NBUCKETS);
	if (b >= NBUCKETS)
		b = NBUCKETS - 1;

	double z = bucket_z(b);
	double wind = wind_at(s->clock);

	d->bucket = b;
	d->z = z;

	double margin, len = drop_len(z);

	if (cfg.snow) {
		/* A flake falls at walking pace, so the wind carries it far
		 * before it lands; the margin follows from how long it is on
		 * screen rather than from a slant. */
		d->vy = (16.0 + 52.0 * z) * cfg.speed * frange(0.9, 1.1);
		d->vx = wind * snow_wind_vx(z);
		d->phase = frange(0.0, 2.0 * M_PI);
		d->sway  = frange(8.0, 30.0) * (0.5 + z);
		d->swayr = frange(0.5, 1.6);

		double cross = s->height / fmax(1.0, d->vy);
		margin = fmin(s->width, fabs(d->vx) * cross + d->sway * 2.0) + 40.0;
	} else {
		/* A little speed jitter so a depth bucket does not read as a layer. */
		d->vy = (420.0 + 1150.0 * z) * cfg.speed * frange(0.95, 1.05);
		d->vx = wind * d->vy * 0.55;

		/* Horizontal margin so the wind slant leaves no gap at the edges. */
		margin = fabs(wind) * s->height * 0.6 + 40.0;
	}

	d->x = frange(-margin, s->width + margin);
	d->y = anywhere ? frange(-s->height, s->height)
	                : frange(-s->height * 0.35, -len);
}

static void splash_spawn(struct surface *s, double x, double y, double z)
{
	for (int i = 0; i < MAX_SPLASHES; i++) {
		struct splash *sp = &s->splashes[i];
		if (sp->alive)
			continue;
		sp->alive = true;
		sp->x = x;
		sp->y = y;
		sp->r = 0.6;
		sp->max_r = 2.5 + 9.0 * z;
		sp->life = 1.0;
		sp->decay = frange(2.6, 4.2);
		return;
	}
}

static void surface_alloc_drops(struct surface *s)
{
	int want = cfg.drops > 0
		? cfg.drops
		: (int)((double)s->width * s->height / 1.0e6 * cfg.density);
	if (want < 8)
		want = 8;

	struct drop *d = realloc(s->drops, (size_t)want * sizeof(*d));
	if (!d) {
		fprintf(stderr, "rainhypr: out of memory for drops\n");
		state.running = false;
		return;
	}
	s->drops = d;

	/* Scatter new drops across the screen so the start does not look empty. */
	for (int i = s->drop_count; i < want; i++)
		drop_spawn(&s->drops[i], s, true);
	s->drop_count = want;
}

static void surface_step(struct surface *s, double dt)
{
	double wind = wind_at(s->clock);

	for (int i = 0; i < s->drop_count; i++) {
		struct drop *d = &s->drops[i];

		if (cfg.snow) {
			/* A flake has little mass to throw around, so it takes
			 * its time coming up to the wind. */
			double target_vx = wind * snow_wind_vx(d->z);
			d->vx += (target_vx - d->vx) * fmin(1.0, dt * 0.8);

			double drift = sin(s->clock * d->swayr + d->phase) * d->sway;
			d->x += (d->vx + drift) * dt;
		} else {
			/* The wind eases horizontal velocity toward its target. */
			double target_vx = wind * d->vy * 0.55;
			d->vx += (target_vx - d->vx) * fmin(1.0, dt * 2.0);

			d->x += d->vx * dt;
		}

		d->y += d->vy * dt;

		/* A streak hangs above its head, a flake is centred on it. */
		double tail = cfg.snow ? drop_len(d->z) * 0.5 : drop_len(d->z);
		if (d->y - tail > s->height) {
			if (cfg.splash && d->z > 0.3 && frand() < 0.55)
				splash_spawn(s, d->x, s->height, d->z);
			drop_spawn(d, s, false);
		}
	}

	for (int i = 0; i < MAX_SPLASHES; i++) {
		struct splash *sp = &s->splashes[i];
		if (!sp->alive)
			continue;
		sp->life -= sp->decay * dt;
		sp->r += (sp->max_r - sp->r) * fmin(1.0, dt * 6.0);
		if (sp->life <= 0.0)
			sp->alive = false;
	}
}

/* Clears only the regions that were drawn into last time. */
static void draw_clear(struct buffer *buf, const struct rectlist *rl)
{
	for (int i = 0; i < rl->n; i++) {
		const struct rect *r = &rl->v[i];
		uint32_t *row = (uint32_t *)buf->data +
		                (size_t)r->y * buf->stride32 + r->x;
		for (int y = 0; y < r->h; y++) {
			memset(row, 0, (size_t)r->w * 4);
			row += buf->stride32;
		}
	}
}

static void draw_drops(struct buffer *buf, struct surface *s,
                       struct rectlist *dirty)
{
	/* Every drop shares one angle: vx/vy = wind * 0.55. Flakes are round
	 * and upright, so their sprite never depends on the wind. */
	double dx = 0.0, dy = 1.0;
	if (!cfg.snow) {
		double wind = wind_at(s->clock);
		dx = wind * 0.55;
		double m = hypot(dx, dy);
		dx /= m; dy /= m;
	}

	if (s->scale != sprite_scale || fabs(dx - sprite_dirx) > 0.002)
		sprites_build(dx, dy, s->scale);

	int sc = s->scale;
	for (int i = 0; i < s->drop_count; i++) {
		const struct drop *d = &s->drops[i];
		const struct sprite *sp = &sprites[d->bucket];

		int px = (int)lrint(d->x * sc) - sp->hx;
		int py = (int)lrint(d->y * sc) - sp->hy;
		if (px >= buf->width || py >= buf->height ||
		    px + sp->w <= 0 || py + sp->h <= 0)
			continue;

		blit_sprite(buf, sp, px, py, dirty);
	}
}

static void draw_splashes(struct buffer *buf, struct surface *s,
                          struct rectlist *dirty)
{
	int live = 0;
	for (int i = 0; i < MAX_SPLASHES; i++)
		if (s->splashes[i].alive)
			live++;
	if (live == 0)
		return;

	/* The blits wrote straight to memory, so cairo must re-read it. */
	cairo_surface_mark_dirty(buf->cairo_surface);

	cairo_t *cr = cairo_create(buf->cairo_surface);
	cairo_scale(cr, s->scale, s->scale);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	cairo_set_line_width(cr, 1.1);

	for (int i = 0; i < MAX_SPLASHES; i++) {
		struct splash *sp = &s->splashes[i];
		if (!sp->alive)
			continue;

		double a = sp->life * sp->life * 0.5 * cfg.alpha;
		cairo_save(cr);
		cairo_translate(cr, sp->x, sp->y);
		cairo_scale(cr, 1.0, 0.42);   /* a flattened arc reads as perspective */
		cairo_set_source_rgba(cr, cfg.r, cfg.g, cfg.b, a);
		cairo_arc(cr, 0, 0, sp->r, M_PI, 2.0 * M_PI);
		cairo_restore(cr);
		cairo_stroke(cr);

		double pad = sp->r + 2.0;
		int x0 = (int)floor((sp->x - pad) * s->scale);
		int y0 = (int)floor((sp->y - pad * 0.42) * s->scale);
		int x1 = (int)ceil((sp->x + pad) * s->scale);
		int y1 = (int)ceil((sp->y + pad * 0.42) * s->scale);
		if (x0 < 0) x0 = 0;
		if (y0 < 0) y0 = 0;
		if (x1 > buf->width)  x1 = buf->width;
		if (y1 > buf->height) y1 = buf->height;
		rectlist_add(dirty, x0, y0, x1 - x0, y1 - y0);
	}

	cairo_destroy(cr);
	cairo_surface_flush(buf->cairo_surface);
}

static void surface_draw(struct surface *s, struct buffer *buf)
{
	draw_clear(buf, &buf->dirty);
	rectlist_reset(&buf->dirty);
	draw_drops(buf, s, &buf->dirty);
	if (cfg.splash)
		draw_splashes(buf, s, &buf->dirty);
}

/* ------------------------------------------------------------------ */
/* Benchmark (--bench): draws to memory with no compositor involved    */
/* ------------------------------------------------------------------ */

static double now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000.0 + ts.tv_nsec / 1.0e6;
}

static int run_bench(int lw, int lh, int32_t scale, int frames)
{
	struct surface s = { .width = lw, .height = lh, .scale = scale };
	surface_alloc_drops(&s);

	int pw = lw * scale, ph = lh * scale;
	int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, pw);
	void *data = calloc(1, (size_t)stride * ph);
	if (!data) {
		fprintf(stderr, "rainhypr: bench: out of memory\n");
		return 1;
	}
	struct buffer buf = {
		.data = data, .width = pw, .height = ph, .stride32 = stride / 4,
		.cairo_surface = cairo_image_surface_create_for_data(
			data, CAIRO_FORMAT_ARGB32, pw, ph, stride),
	};

	/* Run for a moment so some splashes exist. */
	for (int i = 0; i < 120; i++)
		surface_step(&s, 1.0 / 60.0);

	double t_clear = 0, t_drops = 0, t_splash = 0, t_step = 0;
	long dirty_px = 0;

	for (int i = 0; i < frames; i++) {
		double t0 = now_ms();
		surface_step(&s, 1.0 / 60.0);

		double t1 = now_ms();
		draw_clear(&buf, &buf.dirty);
		rectlist_reset(&buf.dirty);

		double t2 = now_ms();
		draw_drops(&buf, &s, &buf.dirty);

		double t3 = now_ms();
		if (cfg.splash)
			draw_splashes(&buf, &s, &buf.dirty);
		double t4 = now_ms();

		for (int j = 0; j < buf.dirty.n; j++)
			dirty_px += (long)buf.dirty.v[j].w * buf.dirty.v[j].h;

		t_step += t1 - t0;
		t_clear += t2 - t1;
		t_drops += t3 - t2;
		t_splash += t4 - t3;
	}

	int live = 0;
	for (int i = 0; i < MAX_SPLASHES; i++)
		if (s.splashes[i].alive)
			live++;

	double total = t_step + t_clear + t_drops + t_splash;
	printf("bench: %dx%d @%dx (buffer %dx%d), %d drops, %d splashes\n",
	       lw, lh, scale, pw, ph, s.drop_count, live);
	printf("  physics   %7.3f ms/frame\n", t_step / frames);
	printf("  clear     %7.3f ms/frame\n", t_clear / frames);
	printf("  drops     %7.3f ms/frame\n", t_drops / frames);
	printf("  splashes  %7.3f ms/frame\n", t_splash / frames);
	printf("  TOTAL     %7.3f ms/frame  = %.1f%% of one core @60Hz\n",
	       total / frames, total / frames / 16.667 * 100.0);
	printf("  dirty     %.2f%% of the screen area\n",
	       (double)dirty_px / frames / ((double)pw * ph) * 100.0);

	cairo_surface_destroy(buf.cairo_surface);
	rectlist_free(&buf.dirty);
	sprites_free();
	free(data);
	free(s.drops);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Shared memory buffers                                               */
/* ------------------------------------------------------------------ */

static int create_shm_file(size_t size)
{
	int fd = memfd_create("rainhypr-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	if (fd < 0)
		return -1;
	if (ftruncate(fd, (off_t)size) < 0) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
	return fd;
}

static void buffer_release(void *data, struct wl_buffer *wl_buffer)
{
	(void)wl_buffer;
	struct buffer *buf = data;
	buf->busy = false;
}

static const struct wl_buffer_listener buffer_listener = {
	.release = buffer_release,
};

static void buffer_destroy(struct buffer *buf)
{
	rectlist_free(&buf->dirty);
	if (buf->cairo_surface)
		cairo_surface_destroy(buf->cairo_surface);
	if (buf->wl_buffer)
		wl_buffer_destroy(buf->wl_buffer);
	/* Only buffer 0 owns the whole mapping (size > 0). */
	if (buf->data && buf->size > 0)
		munmap(buf->data, buf->size);
	memset(buf, 0, sizeof(*buf));
}

static bool surface_realloc_buffers(struct surface *s)
{
	int w = s->width * s->scale;
	int h = s->height * s->scale;
	if (w <= 0 || h <= 0)
		return false;

	/* Reverse order: buffer 0 owns the mapping, so unmap it last. */
	for (int i = BUFFER_COUNT - 1; i >= 0; i--)
		buffer_destroy(&s->buffers[i]);

	int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, w);
	size_t one = (size_t)stride * h;
	size_t total = one * BUFFER_COUNT;

	int fd = create_shm_file(total);
	if (fd < 0) {
		fprintf(stderr, "rainhypr: could not create shm file: %s\n",
		        strerror(errno));
		return false;
	}

	void *data = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		fprintf(stderr, "rainhypr: mmap failed: %s\n", strerror(errno));
		close(fd);
		return false;
	}

	struct wl_shm_pool *pool = wl_shm_create_pool(state.shm, fd, (int32_t)total);
	close(fd);

	for (int i = 0; i < BUFFER_COUNT; i++) {
		struct buffer *buf = &s->buffers[i];
		buf->width = w;
		buf->height = h;
		buf->stride32 = stride / 4;
		buf->data = (char *)data + one * i;
		/* Only the first one tracks the whole mapping. */
		buf->size = (i == 0) ? total : 0;
		buf->busy = false;
		buf->wl_buffer = wl_shm_pool_create_buffer(
			pool, (int32_t)(one * i), w, h, stride, WL_SHM_FORMAT_ARGB8888);
		wl_buffer_add_listener(buf->wl_buffer, &buffer_listener, buf);
		buf->cairo_surface = cairo_image_surface_create_for_data(
			buf->data, CAIRO_FORMAT_ARGB32, w, h, stride);
	}

	wl_shm_pool_destroy(pool);
	s->needs_realloc = false;
	return true;
}

static struct buffer *surface_next_buffer(struct surface *s)
{
	for (int i = 0; i < BUFFER_COUNT; i++) {
		if (!s->buffers[i].busy && s->buffers[i].wl_buffer)
			return &s->buffers[i];
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Frame loop                                                          */
/* ------------------------------------------------------------------ */

static void surface_frame(struct surface *s, uint32_t time);

/*
 * Moves every surface to CPU drawing. GPU mode is the default, so a failing
 * EGL must not take the program down - the rain just continues on the more
 * expensive path.
 */
static void gpu_fallback(const char *why)
{
	if (!cfg.gpu)
		return;
	fprintf(stderr, "rainhypr: %s, falling back to CPU drawing\n", why);
	cfg.gpu = false;

	struct output *out;
	wl_list_for_each(out, &state.outputs, link) {
		struct surface *s = out->surface;
		if (!s)
			continue;
		gpu_surface_fini(s);
		s->needs_realloc = true;
		s->prev_buf = NULL;
		s->damage_all = true;
	}
	gpu_fini();
}

static void frame_done(void *data, struct wl_callback *cb, uint32_t time)
{
	struct surface *s = data;
	wl_callback_destroy(cb);
	s->frame_callback = NULL;
	surface_frame(s, time);
}

static const struct wl_callback_listener frame_listener = {
	.done = frame_done,
};

static void surface_request_frame(struct surface *s)
{
	if (s->frame_callback)
		return;
	s->frame_callback = wl_surface_frame(s->wl_surface);
	wl_callback_add_listener(s->frame_callback, &frame_listener, s);
}

/* Merges dirty regions into a fixed tile grid and posts the tiles. */
static void surface_damage_tiles(struct surface *s, const struct rectlist *lists[2])
{
	int bw = s->width * s->scale, bh = s->height * s->scale;
	int tx = (bw + TILE_PX - 1) / TILE_PX;
	int ty = (bh + TILE_PX - 1) / TILE_PX;

	if (tx != s->tiles_x || ty != s->tiles_y) {
		free(s->tiles);
		s->tiles = calloc((size_t)tx * ty, 1);
		s->tiles_x = tx;
		s->tiles_y = ty;
	}
	if (!s->tiles) {
		wl_surface_damage_buffer(s->wl_surface, 0, 0, INT32_MAX, INT32_MAX);
		return;
	}
	memset(s->tiles, 0, (size_t)tx * ty);

	for (int l = 0; l < 2; l++) {
		if (!lists[l])
			continue;
		for (int i = 0; i < lists[l]->n; i++) {
			const struct rect *r = &lists[l]->v[i];
			int x0 = r->x / TILE_PX, x1 = (r->x + r->w - 1) / TILE_PX;
			int y0 = r->y / TILE_PX, y1 = (r->y + r->h - 1) / TILE_PX;
			for (int y = y0; y <= y1 && y < ty; y++)
				for (int x = x0; x <= x1 && x < tx; x++)
					s->tiles[y * tx + x] = 1;
		}
	}

	/* Merge adjacent tiles per row to cut down the number of regions. */
	for (int y = 0; y < ty; y++) {
		int x = 0;
		while (x < tx) {
			if (!s->tiles[y * tx + x]) {
				x++;
				continue;
			}
			int run = x;
			while (run < tx && s->tiles[y * tx + run])
				run++;
			wl_surface_damage_buffer(s->wl_surface, x * TILE_PX, y * TILE_PX,
			                         (run - x) * TILE_PX, TILE_PX);
			x = run;
		}
	}
}

static void surface_arm_timer(struct surface *s, double seconds)
{
	if (s->timer_fd < 0)
		return;
	if (seconds < 0.0005)
		seconds = 0.0005;

	struct itimerspec its = {0};
	its.it_value.tv_sec = (time_t)seconds;
	its.it_value.tv_nsec = (long)((seconds - (double)its.it_value.tv_sec) * 1e9);
	timerfd_settime(s->timer_fd, 0, &its, NULL);
}

/* The surface a fired fps-limit timer belongs to, or NULL if it is gone. */
static struct surface *surface_by_timer(int fd)
{
	struct output *o;
	wl_list_for_each(o, &state.outputs, link)
		if (o->surface && o->surface->timer_fd == fd)
			return o->surface;
	return NULL;
}

static void surface_frame(struct surface *s, uint32_t time)
{
	if (!s->configured || s->paused)
		return;

	double dt;
	if (s->last_time == 0) {
		dt = 1.0 / 60.0;
	} else {
		dt = (double)(uint32_t)(time - s->last_time) / 1000.0;
		if (dt < 0.0 || dt > 0.25)
			dt = 1.0 / 60.0;   /* long pause or a wrapped timestamp */
	}
	s->last_time = time;
	s->clock += dt;

	surface_step(s, dt);

	/*
	 * fps limit: wait out the skipped frames on a timer rather than asking
	 * for another frame callback. A pending callback keeps the compositor
	 * redrawing the whole output every refresh, which on a full-screen
	 * surface costs far more than our own drawing does; with no callback
	 * outstanding and nothing committed it can leave the screen alone.
	 *
	 * This is only safe once the surface already has a buffer - before that
	 * it would stay unmapped and no frame callbacks would ever arrive.
	 */
	if (cfg.fps > 0 && (s->prev_buf || (cfg.gpu && s->gpu_drawn))) {
		s->render_acc += dt;
		double period = 1.0 / cfg.fps;
		if (s->render_acc < period) {
			surface_arm_timer(s, period - s->render_acc);
			return;
		}
		s->render_acc = 0.0;
	}

	if (cfg.gpu) {
		/* Request the frame before the swap so both land in one commit. */
		gpu_surface_resize(s);
		surface_request_frame(s);
		if (gpu_render(s)) {
			s->gpu_drawn = true;
			return;
		}
		/* Failed: fall back to CPU drawing and render this frame there. */
		gpu_fallback("GPU drawing failed");
	}

	if (s->needs_realloc) {
		if (!surface_realloc_buffers(s))
			return;
		s->prev_buf = NULL;
		s->damage_all = true;
	}

	struct buffer *buf = surface_next_buffer(s);
	if (!buf) {
		/* Both buffers are busy; try again on the next frame. */
		surface_request_frame(s);
		wl_surface_commit(s->wl_surface);
		return;
	}

	surface_draw(s, buf);

	buf->busy = true;
	surface_request_frame(s);
	wl_surface_attach(s->wl_surface, buf->wl_buffer, 0, 0);

	/*
	 * Damage describes the difference from what the compositor shows now,
	 * that is, the previous frame's buffer. What changed is its drops (which
	 * disappear) plus this buffer's new drops.
	 */
	if (s->damage_all || cfg.damage == DAMAGE_FULL ||
	    state.compositor_version < 4) {
		if (state.compositor_version >= 4)
			wl_surface_damage_buffer(s->wl_surface, 0, 0, INT32_MAX, INT32_MAX);
		else
			wl_surface_damage(s->wl_surface, 0, 0, INT32_MAX, INT32_MAX);
		s->damage_all = false;
	} else {
		const struct rectlist *lists[2] = {
			s->prev_buf ? &s->prev_buf->dirty : NULL,
			&buf->dirty,
		};

		if (cfg.damage == DAMAGE_RECTS) {
			for (int l = 0; l < 2; l++) {
				if (!lists[l])
					continue;
				for (int i = 0; i < lists[l]->n; i++) {
					const struct rect *r = &lists[l]->v[i];
					wl_surface_damage_buffer(s->wl_surface,
					                         r->x, r->y, r->w, r->h);
				}
			}
		} else {
			surface_damage_tiles(s, lists);
		}
	}

	s->prev_buf = buf;
	wl_surface_commit(s->wl_surface);
}

/* ------------------------------------------------------------------ */
/* layer surface                                                       */
/* ------------------------------------------------------------------ */

static void surface_destroy(struct surface *s)
{
	if (!s)
		return;
	if (s->frame_callback)
		wl_callback_destroy(s->frame_callback);
	if (s->timer_fd >= 0)
		close(s->timer_fd);
	if (cfg.gpu)
		gpu_surface_fini(s);
	for (int i = BUFFER_COUNT - 1; i >= 0; i--)
		buffer_destroy(&s->buffers[i]);
	if (s->layer_surface)
		zwlr_layer_surface_v1_destroy(s->layer_surface);
	if (s->wl_surface)
		wl_surface_destroy(s->wl_surface);
	free(s->drops);
	free(s->tiles);
	free(s);
}

static bool output_covered(const struct output *out);

static void layer_surface_configure(void *data,
                                    struct zwlr_layer_surface_v1 *ls,
                                    uint32_t serial, uint32_t w, uint32_t h)
{
	struct surface *s = data;
	zwlr_layer_surface_v1_ack_configure(ls, serial);

	if ((int)w != s->width || (int)h != s->height) {
		s->width = (int)w;
		s->height = (int)h;
		s->needs_realloc = true;
		s->drop_count = 0;   /* size changed: respawn the drops */
		surface_alloc_drops(s);
	}

	if (!s->configured) {
		if (cfg.gpu && !gpu_surface_init(s))
			gpu_fallback("EGL surface setup failed");
		s->configured = true;

		/*
		 * A surface can appear long after the rain was switched off -
		 * unplugging a monitor, or switching one off, takes the output
		 * global away and brings a fresh one back. Start it in whatever
		 * state the rain is actually in, or the new surface would draw
		 * while the tray icon still says off, and the next click would
		 * only put the two back in agreement.
		 */
		s->paused = !state.rain_on || output_covered(s->output);
		if (!s->paused)
			surface_frame(s, 0);
	}
}

static void layer_surface_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
	(void)ls;
	struct surface *s = data;
	if (s->output)
		s->output->surface = NULL;
	surface_destroy(s);
}

static const struct zwlr_layer_surface_v1_listener layer_surface_listener = {
	.configure = layer_surface_configure,
	.closed = layer_surface_closed,
};

static void output_create_surface(struct output *out)
{
	if (out->surface)
		return;
	if (cfg.output_name && (!out->name || strcmp(cfg.output_name, out->name) != 0))
		return;

	struct surface *s = calloc(1, sizeof(*s));
	if (!s)
		return;

	s->output = out;
	s->timer_fd = cfg.fps > 0
		? timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC)
		: -1;
	s->scale = cfg.scale > 0 ? cfg.scale : (out->scale > 0 ? out->scale : 1);
	s->wl_surface = wl_compositor_create_surface(state.compositor);

	/* Empty input region: clicks pass through to the desktop. */
	struct wl_region *empty = wl_compositor_create_region(state.compositor);
	wl_surface_set_input_region(s->wl_surface, empty);
	wl_region_destroy(empty);

	wl_surface_set_buffer_scale(s->wl_surface, s->scale);

	s->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
		state.layer_shell, s->wl_surface, out->wl_output, cfg.layer, "rainhypr");
	zwlr_layer_surface_v1_add_listener(s->layer_surface,
	                                   &layer_surface_listener, s);
	zwlr_layer_surface_v1_set_anchor(s->layer_surface,
		ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
		ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
	zwlr_layer_surface_v1_set_size(s->layer_surface, 0, 0);
	/* -1 = ignore panel exclusive zones and cover the whole output. */
	zwlr_layer_surface_v1_set_exclusive_zone(s->layer_surface, -1);
	zwlr_layer_surface_v1_set_keyboard_interactivity(
		s->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);

	wl_surface_commit(s->wl_surface);
	out->surface = s;
}

/* ------------------------------------------------------------------ */
/* wl_output                                                           */
/* ------------------------------------------------------------------ */

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t sp, const char *make,
                            const char *model, int32_t tr)
{
	(void)d; (void)o; (void)x; (void)y; (void)pw; (void)ph;
	(void)sp; (void)make; (void)model; (void)tr;
}

static void output_mode(void *d, struct wl_output *o, uint32_t f,
                        int32_t w, int32_t h, int32_t r)
{
	(void)d; (void)o; (void)f; (void)w; (void)h; (void)r;
}

static void output_scale(void *data, struct wl_output *o, int32_t factor)
{
	(void)o;
	struct output *out = data;
	out->scale = factor;
}

static void output_name(void *data, struct wl_output *o, const char *name)
{
	(void)o;
	struct output *out = data;
	free(out->name);
	out->name = strdup(name);
}

static void output_description(void *d, struct wl_output *o, const char *desc)
{
	(void)d; (void)o; (void)desc;
}

static void output_done(void *data, struct wl_output *o)
{
	(void)o;
	struct output *out = data;

	if (!out->surface) {
		output_create_surface(out);
	} else if (cfg.scale == 0 && out->surface->scale != out->scale) {
		struct surface *s = out->surface;
		s->scale = out->scale > 0 ? out->scale : 1;
		wl_surface_set_buffer_scale(s->wl_surface, s->scale);
		s->needs_realloc = true;
	}
}

static const struct wl_output_listener output_listener = {
	.geometry = output_geometry,
	.mode = output_mode,
	.done = output_done,
	.scale = output_scale,
	.name = output_name,
	.description = output_description,
};

/* ------------------------------------------------------------------ */
/* Registry                                                            */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Foreign toplevels: hold still under a fullscreen window             */
/* ------------------------------------------------------------------ */

/*
 * Drawing under a window that covers the whole output is wasted work, and it
 * is expensive work: while we keep committing, the compositor has to blend
 * the output every refresh instead of scanning the fullscreen window out
 * directly. The foreign toplevel protocol is what tells us that is happening.
 */

static void surface_set_paused(struct surface *s, bool paused)
{
	if (s->paused == paused)
		return;
	s->paused = paused;

	if (paused) {
		if (s->timer_fd >= 0) {
			struct itimerspec off = {0};
			timerfd_settime(s->timer_fd, 0, &off, NULL);
		}
		return;   /* no callback requested, no commit: we go quiet */
	}

	/* Resuming: the clock jumped, so start dt fresh rather than let the
	 * whole pause land on one frame. */
	s->last_time = 0;
	s->render_acc = 0.0;
	if (!s->frame_callback)
		surface_frame(s, (uint32_t)now_ms());
}

/*
 * The protocol says nothing about workspaces, so a fullscreen window sitting
 * on a hidden workspace looks exactly like one in front of us. Requiring it to
 * be activated as well sorts that out: switching away from the workspace moves
 * the activation elsewhere. The cost is that a fullscreen window which loses
 * focus lets the rain start again underneath it - invisible, only wasteful.
 */
static bool output_covered(const struct output *out)
{
	struct toplevel *t;
	wl_list_for_each(t, &state.toplevels, link) {
		if (!t->fullscreen || t->minimized || !t->activated)
			continue;
		for (int i = 0; i < t->noutputs; i++)
			if (t->outputs[i] == out->wl_output)
				return true;
	}
	return false;
}

/* Blank the surface so switching the rain off actually clears the screen. */
static void surface_blank(struct surface *s)
{
	if (!s->configured)
		return;

	if (cfg.gpu && s->gpu_drawn) {
		gpu_clear(s);
		return;
	}

	struct buffer *buf = surface_next_buffer(s);
	if (!buf)
		return;

	memset(buf->data, 0, buf->size);
	rectlist_reset(&buf->dirty);
	buf->busy = true;

	wl_surface_attach(s->wl_surface, buf->wl_buffer, 0, 0);
	if (state.compositor_version >= 4)
		wl_surface_damage_buffer(s->wl_surface, 0, 0, INT32_MAX, INT32_MAX);
	else
		wl_surface_damage(s->wl_surface, 0, 0, INT32_MAX, INT32_MAX);

	s->prev_buf = buf;
	s->damage_all = true;
	wl_surface_commit(s->wl_surface);
}

/* A surface draws when the rain is on and nothing is covering its output. */
static void surface_apply_pause(struct output *out)
{
	if (!out->surface)
		return;
	surface_set_paused(out->surface, !state.rain_on || output_covered(out));
}

static void toplevels_apply(void)
{
	struct output *out;
	wl_list_for_each(out, &state.outputs, link)
		surface_apply_pause(out);
}

bool rain_enabled(void)
{
	return state.rain_on;
}

bool rain_snow(void)
{
	return cfg.snow;
}

/*
 * Rain and snow differ in the sprites, the fall speed and the drift, so the
 * switch has to throw away everything derived from the old mode: the cached
 * CPU sprites, the GPU atlas, and the drops themselves, whose velocities
 * belong to the mode they were spawned in.
 */
void rain_set_snow(bool on)
{
	if (cfg.snow == on)
		return;
	cfg.snow = on;

	/* Snow does not splash. Going back to rain restores whatever the
	 * command line asked for rather than forcing splashes on. */
	cfg.splash = on ? false : splash_wanted;

	sprites_free();          /* CPU: rebuilt on the next draw */
	gpu_invalidate_atlas();  /* GPU: rebuilt once a context is current */

	struct output *out;
	wl_list_for_each(out, &state.outputs, link) {
		struct surface *s = out->surface;
		if (!s)
			continue;

		/* Spawn across the whole height: starting them all above the
		 * screen would leave it empty for a second. */
		for (int i = 0; i < s->drop_count; i++)
			drop_spawn(&s->drops[i], s, true);
		for (int i = 0; i < MAX_SPLASHES; i++)
			s->splashes[i].alive = false;

		s->damage_all = true;
	}
}

void rain_quit(void)
{
	state.running = false;
}

void rain_set_enabled(bool on)
{
	if (state.rain_on == on)
		return;
	state.rain_on = on;

	struct output *out;
	wl_list_for_each(out, &state.outputs, link) {
		/* Blank before pausing: pausing alone would freeze the last
		 * frame on screen rather than clear it. */
		if (!on && out->surface)
			surface_blank(out->surface);
		surface_apply_pause(out);
	}
}

static void toplevel_title(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                           const char *title)
{
	(void)data; (void)h; (void)title;
}

static void toplevel_app_id(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                            const char *app_id)
{
	(void)data; (void)h; (void)app_id;
}

static void toplevel_output_enter(void *data,
                                  struct zwlr_foreign_toplevel_handle_v1 *h,
                                  struct wl_output *output)
{
	(void)h;
	struct toplevel *t = data;

	for (int i = 0; i < t->noutputs; i++)
		if (t->outputs[i] == output)
			return;
	if (t->noutputs < TOPLEVEL_MAX_OUTPUTS)
		t->outputs[t->noutputs++] = output;
}

static void toplevel_output_leave(void *data,
                                  struct zwlr_foreign_toplevel_handle_v1 *h,
                                  struct wl_output *output)
{
	(void)h;
	struct toplevel *t = data;

	for (int i = 0; i < t->noutputs; i++) {
		if (t->outputs[i] != output)
			continue;
		t->outputs[i] = t->outputs[--t->noutputs];
		return;
	}
}

/* State is a full replacement, and it only takes effect on done. */
static void toplevel_state(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                           struct wl_array *states)
{
	(void)h;
	struct toplevel *t = data;

	t->next_fullscreen = false;
	t->next_minimized = false;
	t->next_activated = false;

	uint32_t *st;
	wl_array_for_each(st, states) {
		if (*st == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN)
			t->next_fullscreen = true;
		else if (*st == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED)
			t->next_minimized = true;
		else if (*st == ZWLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED)
			t->next_activated = true;
	}
}

static void toplevel_done(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
	(void)h;
	struct toplevel *t = data;

	t->fullscreen = t->next_fullscreen;
	t->minimized = t->next_minimized;
	t->activated = t->next_activated;
	toplevels_apply();
}

static void toplevel_closed(void *data, struct zwlr_foreign_toplevel_handle_v1 *h)
{
	struct toplevel *t = data;

	wl_list_remove(&t->link);
	zwlr_foreign_toplevel_handle_v1_destroy(h);
	free(t);
	toplevels_apply();
}

static void toplevel_parent(void *data, struct zwlr_foreign_toplevel_handle_v1 *h,
                            struct zwlr_foreign_toplevel_handle_v1 *parent)
{
	(void)data; (void)h; (void)parent;
}

static const struct zwlr_foreign_toplevel_handle_v1_listener toplevel_listener = {
	.title        = toplevel_title,
	.app_id       = toplevel_app_id,
	.output_enter = toplevel_output_enter,
	.output_leave = toplevel_output_leave,
	.state        = toplevel_state,
	.done         = toplevel_done,
	.closed       = toplevel_closed,
	.parent       = toplevel_parent,
};

static void toplevel_manager_toplevel(void *data,
                                      struct zwlr_foreign_toplevel_manager_v1 *mgr,
                                      struct zwlr_foreign_toplevel_handle_v1 *handle)
{
	(void)data; (void)mgr;

	struct toplevel *t = calloc(1, sizeof(*t));
	if (!t) {
		zwlr_foreign_toplevel_handle_v1_destroy(handle);
		return;
	}
	t->handle = handle;
	wl_list_insert(&state.toplevels, &t->link);
	zwlr_foreign_toplevel_handle_v1_add_listener(handle, &toplevel_listener, t);
}

static void toplevel_manager_finished(void *data,
                                      struct zwlr_foreign_toplevel_manager_v1 *mgr)
{
	(void)data;
	zwlr_foreign_toplevel_manager_v1_destroy(mgr);
	state.toplevel_manager = NULL;
}

static const struct zwlr_foreign_toplevel_manager_v1_listener toplevel_manager_listener = {
	.toplevel = toplevel_manager_toplevel,
	.finished = toplevel_manager_finished,
};

/* ------------------------------------------------------------------ */
/* registry                                                            */
/* ------------------------------------------------------------------ */

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *iface, uint32_t version)
{
	(void)data;

	if (strcmp(iface, wl_compositor_interface.name) == 0) {
		uint32_t v = version < 4 ? version : 4;
		state.compositor_version = v;
		state.compositor = wl_registry_bind(reg, name, &wl_compositor_interface, v);
	} else if (strcmp(iface, wl_shm_interface.name) == 0) {
		state.shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
		uint32_t v = version < 4 ? version : 4;
		state.layer_shell = wl_registry_bind(reg, name,
		                                     &zwlr_layer_shell_v1_interface, v);
	} else if (cfg.pause_fullscreen &&
	           strcmp(iface, zwlr_foreign_toplevel_manager_v1_interface.name) == 0) {
		/* The fullscreen state is only reported from version 2 on. */
		if (version < 2)
			return;
		uint32_t v = version < 3 ? version : 3;
		state.toplevel_manager = wl_registry_bind(reg, name,
			&zwlr_foreign_toplevel_manager_v1_interface, v);
		zwlr_foreign_toplevel_manager_v1_add_listener(
			state.toplevel_manager, &toplevel_manager_listener, NULL);
	} else if (strcmp(iface, wl_output_interface.name) == 0) {
		struct output *out = calloc(1, sizeof(*out));
		if (!out)
			return;
		uint32_t v = version < 4 ? version : 4;
		out->global_name = name;
		out->scale = 1;
		out->wl_output = wl_registry_bind(reg, name, &wl_output_interface, v);
		wl_output_add_listener(out->wl_output, &output_listener, out);
		wl_list_insert(&state.outputs, &out->link);
	}
}

static void registry_global_remove(void *data, struct wl_registry *reg,
                                   uint32_t name)
{
	(void)data; (void)reg;

	struct output *out, *tmp;
	wl_list_for_each_safe(out, tmp, &state.outputs, link) {
		if (out->global_name != name)
			continue;
		wl_list_remove(&out->link);
		surface_destroy(out->surface);
		wl_output_destroy(out->wl_output);
		free(out->name);
		free(out);
		return;
	}
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

/* ------------------------------------------------------------------ */
/* Command line                                                        */
/* ------------------------------------------------------------------ */

static void usage(const char *argv0)
{
	printf(
"Usage: %s [options]\n"
"\n"
"A rain animation over the wallpaper (wlr-layer-shell, e.g. Hyprland/sway).\n"
"\n"
"  -n, --drops N       number of drops (default: derived from density)\n"
"  -D, --density N     drops per megapixel (default 400)\n"
"  -s, --speed N       speed multiplier (default 1.15)\n"
"  -w, --wind N        wind slant, -1..1 (default 0.12)\n"
"  -g, --gust N        gust strength (default 0.35)\n"
"  -a, --alpha N       opacity 0..1 (default 1.0)\n"
"  -c, --color RRGGBB  drop colour (default B8D1F2)\n"
"  -f, --fps N         frame rate cap (default: output refresh rate)\n"
"  -l, --layer NAME    background|bottom|top|overlay (default bottom)\n"
"  -o, --output NAME   restrict to this output, e.g. HDMI-A-2 (default: all)\n"
"  -S, --no-splash     no splashes along the bottom edge\n"
"      --cpu           draw in software (the GPU is used by default)\n"
"      --scale N       draw resolution: 1 = lightest, 0 = output scale\n"
"                      (--cpu only)\n"
"      --damage MODE   full|tiles|rects, default full (--cpu only)\n"
"      --no-pause      keep drawing under a fullscreen window\n"
"      --no-tray       no tray icon\n"
"      --snow          snowflakes instead of rain: slower, drifting, and\n"
"                      white unless -c says otherwise. Implies -S\n"
"      --bench         measure CPU drawing speed with no compositor\n"
"  -h, --help          this help\n"
"\n"
"Quit with Ctrl-C or SIGTERM.\n", argv0);
}

static bool parse_color(const char *str, double *r, double *g, double *b)
{
	if (*str == '#')
		str++;
	if (strlen(str) != 6)
		return false;
	char *end;
	long v = strtol(str, &end, 16);
	if (*end != '\0')
		return false;
	*r = ((v >> 16) & 0xff) / 255.0;
	*g = ((v >> 8) & 0xff) / 255.0;
	*b = (v & 0xff) / 255.0;
	return true;
}

static bool parse_layer(const char *str, uint32_t *layer)
{
	if (strcmp(str, "background") == 0)
		*layer = ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND;
	else if (strcmp(str, "bottom") == 0)
		*layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM;
	else if (strcmp(str, "top") == 0)
		*layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
	else if (strcmp(str, "overlay") == 0)
		*layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
	else
		return false;
	return true;
}

static bool bench_mode = false;
static bool color_set = false;

static bool parse_args(int argc, char **argv)
{
	static const struct option opts[] = {
		{ "drops",     required_argument, NULL, 'n' },
		{ "density",   required_argument, NULL, 'D' },
		{ "speed",     required_argument, NULL, 's' },
		{ "wind",      required_argument, NULL, 'w' },
		{ "gust",      required_argument, NULL, 'g' },
		{ "alpha",     required_argument, NULL, 'a' },
		{ "color",     required_argument, NULL, 'c' },
		{ "fps",       required_argument, NULL, 'f' },
		{ "layer",     required_argument, NULL, 'l' },
		{ "output",    required_argument, NULL, 'o' },
		{ "no-splash", no_argument,       NULL, 'S' },
		{ "bench",     no_argument,       NULL,  1  },
		{ "snow",      no_argument,       NULL,  7  },
		{ "damage",    required_argument, NULL,  2  },
		{ "scale",     required_argument, NULL,  3  },
		{ "gpu",       no_argument,       NULL, 'G' },
		{ "cpu",       no_argument,       NULL,  4  },
		{ "no-pause",  no_argument,       NULL,  5  },
		{ "no-tray",   no_argument,       NULL,  6  },
		{ "help",      no_argument,       NULL, 'h' },
		{ 0, 0, 0, 0 },
	};

	int c;
	while ((c = getopt_long(argc, argv, "n:D:s:w:g:a:c:f:l:o:SGh", opts, NULL)) != -1) {
		switch (c) {
		case 'n': cfg.drops = atoi(optarg); break;
		case 'D': cfg.density = atof(optarg); break;
		case 's': cfg.speed = atof(optarg); break;
		case 'w': cfg.wind = atof(optarg); break;
		case 'g': cfg.gust = atof(optarg); break;
		case 'a': cfg.alpha = atof(optarg); break;
		case 'f': cfg.fps = atoi(optarg); break;
		case 'S': cfg.splash = false; break;
		case 'G': cfg.gpu = true; break;
		case  4 : cfg.gpu = false; break;
		case  5 : cfg.pause_fullscreen = false; break;
		case  6 : cfg.tray = false; break;
		case 'c':
			if (!parse_color(optarg, &cfg.r, &cfg.g, &cfg.b)) {
				fprintf(stderr, "rainhypr: invalid colour '%s'\n", optarg);
				return false;
			}
			color_set = true;
			break;
		case 'l':
			if (!parse_layer(optarg, &cfg.layer)) {
				fprintf(stderr, "rainhypr: unknown layer '%s'\n", optarg);
				return false;
			}
			break;
		case 'o': cfg.output_name = optarg; break;
		case  1 : bench_mode = true; break;
		case  7 : cfg.snow = true; break;
		case  3 : cfg.scale = atoi(optarg); break;
		case  2 :
			if (strcmp(optarg, "full") == 0)
				cfg.damage = DAMAGE_FULL;
			else if (strcmp(optarg, "tiles") == 0)
				cfg.damage = DAMAGE_TILES;
			else if (strcmp(optarg, "rects") == 0)
				cfg.damage = DAMAGE_RECTS;
			else {
				fprintf(stderr, "rainhypr: --damage: full|tiles|rects\n");
				return false;
			}
			break;
		case 'h': usage(argv[0]); exit(0);
		default: usage(argv[0]); return false;
		}
	}

	if (cfg.speed <= 0.0)
		cfg.speed = 0.01;
	if (cfg.alpha < 0.0)
		cfg.alpha = 0.0;
	if (cfg.alpha > 1.0)
		cfg.alpha = 1.0;

	splash_wanted = cfg.splash;
	if (cfg.snow) {
		/* Snow does not splash, and the rain default is a cold blue
		 * that reads as grey once it stops being a highlight. */
		cfg.splash = false;
		if (!color_set) {
			cfg.r = 0.97;
			cfg.g = 0.98;
			cfg.b = 1.0;
		}
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
	if (!parse_args(argc, argv))
		return 1;

	srandom((unsigned)(time(NULL) ^ getpid()));

	if (bench_mode)
		return run_bench(1920, 1080, 2, 200);

	wl_list_init(&state.outputs);
	wl_list_init(&state.toplevels);

	if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
		fprintf(stderr, "rainhypr: pipe2 failed: %s\n", strerror(errno));
		return 1;
	}

	struct sigaction sa = { .sa_handler = on_signal, .sa_flags = SA_RESTART };
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	state.display = wl_display_connect(NULL);
	if (!state.display) {
		fprintf(stderr, "rainhypr: could not connect to Wayland "
		                "(is WAYLAND_DISPLAY set?)\n");
		return 1;
	}

	if (cfg.gpu && !gpu_init(state.display)) {
		fprintf(stderr, "rainhypr: GPU mode unavailable, "
		                "falling back to CPU drawing\n");
		cfg.gpu = false;
	}

	state.registry = wl_display_get_registry(state.display);
	wl_registry_add_listener(state.registry, &registry_listener, NULL);

	/* 1. kierros: globaalit. 2. kierros: outputtien nimet/skaalat + surfacet. */
	wl_display_roundtrip(state.display);

	if (!state.compositor || !state.shm) {
		fprintf(stderr, "rainhypr: wl_compositor or wl_shm is missing\n");
		return 1;
	}
	if (!state.layer_shell) {
		fprintf(stderr, "rainhypr: the compositor does not support wlr-layer-shell\n");
		return 1;
	}

	wl_display_roundtrip(state.display);

	bool any = false;
	struct output *out;
	wl_list_for_each(out, &state.outputs, link) {
		if (out->surface)
			any = true;
	}
	if (!any) {
		fprintf(stderr, "rainhypr: no outputs found%s%s\n",
		        cfg.output_name ? " named " : "",
		        cfg.output_name ? cfg.output_name : "");
		return 1;
	}

	if (cfg.tray)
		tray_init();

	int wl_fd = wl_display_get_fd(state.display);

	while (state.running) {
		/*
		 * Drain the bus first: sd-bus reports no poll events while its
		 * read queue is occupied, and a toggle arriving here turns into
		 * wayland requests that the flush below sends out.
		 */
		tray_dispatch();

		/* Prepare the read before polling so no events are lost. */
		while (wl_display_prepare_read(state.display) != 0) {
			if (wl_display_dispatch_pending(state.display) < 0) {
				state.running = false;
				break;
			}
		}
		if (!state.running)
			break;

		if (wl_display_flush(state.display) < 0 && errno != EAGAIN) {
			wl_display_cancel_read(state.display);
			break;
		}

		/*
		 * The wayland socket, the signal pipe, and one fps-limit timer
		 * per output. Outputs beyond the array simply keep drawing at
		 * the refresh rate.
		 */
		struct pollfd fds[3 + MAX_TIMER_FDS] = {
			{ .fd = wl_fd,       .events = POLLIN },
			{ .fd = sig_pipe[0], .events = POLLIN },
		};
		int nfds = 2;

		wl_list_for_each(out, &state.outputs, link) {
			if (nfds == 2 + MAX_TIMER_FDS)
				break;
			if (!out->surface || out->surface->timer_fd < 0)
				continue;
			fds[nfds].fd = out->surface->timer_fd;
			fds[nfds].events = POLLIN;
			nfds++;
		}

		int ntimers = nfds;
		int tray_slot = -1;
		if (tray_fd() >= 0) {
			tray_slot = nfds;
			fds[nfds].fd = tray_fd();
			fds[nfds].events = tray_events();
			nfds++;
		}

		if (poll(fds, (nfds_t)nfds, -1) < 0) {
			wl_display_cancel_read(state.display);
			if (errno == EINTR)
				continue;
			break;
		}

		if (fds[1].revents & POLLIN) {   /* SIGINT / SIGTERM */
			wl_display_cancel_read(state.display);
			state.running = false;
			break;
		}

		if (fds[0].revents & POLLIN) {
			if (wl_display_read_events(state.display) < 0)
				break;
			if (wl_display_dispatch_pending(state.display) < 0)
				break;
		} else {
			wl_display_cancel_read(state.display);
			if (fds[0].revents & (POLLERR | POLLHUP))
				break;   /* the compositor closed the connection */
		}

		/*
		 * Draw the frames the fps limit deferred. Look the surface up by
		 * fd rather than caching it: dispatching above may have torn one
		 * down if an output was unplugged.
		 */
		if (tray_slot >= 0 && fds[tray_slot].revents)
			tray_dispatch();

		for (int i = 2; i < ntimers; i++) {
			if (!(fds[i].revents & POLLIN))
				continue;

			uint64_t ticks;
			if (read(fds[i].fd, &ticks, sizeof(ticks)) != sizeof(ticks))
				continue;

			/*
			 * now_ms() is CLOCK_MONOTONIC, the same base wlroots
			 * stamps frame callbacks with, so dt stays sane when the
			 * two paths alternate.
			 */
			struct surface *s = surface_by_timer(fds[i].fd);
			if (s)
				surface_frame(s, (uint32_t)now_ms());
		}
	}

	struct output *tmp;
	wl_list_for_each_safe(out, tmp, &state.outputs, link) {
		wl_list_remove(&out->link);
		surface_destroy(out->surface);
		wl_output_destroy(out->wl_output);
		free(out->name);
		free(out);
	}
	tray_fini();

	struct toplevel *t, *ttmp;
	wl_list_for_each_safe(t, ttmp, &state.toplevels, link) {
		wl_list_remove(&t->link);
		zwlr_foreign_toplevel_handle_v1_destroy(t->handle);
		free(t);
	}
	if (state.toplevel_manager)
		zwlr_foreign_toplevel_manager_v1_destroy(state.toplevel_manager);
	if (state.layer_shell)
		zwlr_layer_shell_v1_destroy(state.layer_shell);
	if (state.compositor)
		wl_compositor_destroy(state.compositor);
	if (state.shm)
		wl_shm_destroy(state.shm);
	sprites_free();
	if (cfg.gpu)
		gpu_fini();
	wl_registry_destroy(state.registry);
	wl_display_disconnect(state.display);
	return 0;
}
