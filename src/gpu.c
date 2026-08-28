/*
 * rainhypr - GPU drawing with EGL and OpenGL ES 2.
 *
 * In CPU mode every frame is written to shared memory and the compositor has
 * to upload the whole buffer to the GPU (33 MB per frame at 4K). Here the
 * drops are drawn on the GPU directly: they are all pieces of a single
 * texture atlas and go out as one draw call.
 *
 * The atlas is drawn once with cairo. Drops sit in it upright, and the wind
 * slant is applied by rotating the quad at the vertex level, so the atlas
 * never has to be rebuilt when the wind changes.
 */

#define _GNU_SOURCE

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <wayland-egl.h>

#include "rainhypr.h"

/* The atlas is drawn at this supersampling factor so that a single atlas
 * serves every output scale; the GPU filters it down to the final size. */
#define ATLAS_SS 4

/* Radius of the splash arc in the atlas (supersampled pixels). */
#define SPLASH_R 24

struct atlas_item {
	float u0, v0, u1, v1;   /* texture coordinates */
	float w, h;             /* size in logical pixels */
};

struct gpu_surface {
	struct wl_egl_window *egl_window;
	EGLSurface egl_surface;
	int width, height;      /* buffer pixels */
};

static struct {
	bool ready;
	EGLDisplay dpy;
	EGLContext ctx;
	EGLConfig config;

	GLuint program;
	GLuint texture;
	GLuint vbo;
	GLint a_pos, a_uv, a_alpha;
	GLint u_viewport, u_tex;

	struct atlas_item drops[NBUCKETS];
	struct atlas_item splash;

	float *verts;           /* streamed vertex buffer */
	int vert_cap;           /* capacity in vertices */

	bool atlas_stale;       /* rain/snow changed: rebuild before drawing */
} gpu;

/* Per vertex: x, y, u, v, alpha */
#define VERT_FLOATS 5

/* ------------------------------------------------------------------ */
/* Shaderit                                                            */
/* ------------------------------------------------------------------ */

static const char vertex_src[] =
	"attribute vec2 a_pos;\n"
	"attribute vec2 a_uv;\n"
	"attribute float a_alpha;\n"
	"uniform vec2 u_viewport;\n"
	"varying vec2 v_uv;\n"
	"varying float v_alpha;\n"
	"void main() {\n"
	"  vec2 n = a_pos / u_viewport * 2.0 - 1.0;\n"
	"  gl_Position = vec4(n.x, -n.y, 0.0, 1.0);\n"
	"  v_uv = a_uv;\n"
	"  v_alpha = a_alpha;\n"
	"}\n";

/* The atlas is premultiplied alpha, so the alpha factor is premultiplied too. */
static const char fragment_src[] =
	"precision mediump float;\n"
	"uniform sampler2D u_tex;\n"
	"varying vec2 v_uv;\n"
	"varying float v_alpha;\n"
	"void main() {\n"
	"  gl_FragColor = texture2D(u_tex, v_uv) * v_alpha;\n"
	"}\n";

static GLuint compile_shader(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);

	GLint ok = 0;
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetShaderInfoLog(sh, sizeof(log), NULL, log);
		fprintf(stderr, "rainhypr: shader compilation failed: %s\n", log);
		glDeleteShader(sh);
		return 0;
	}
	return sh;
}

static bool build_program(void)
{
	GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_src);
	if (!vs || !fs)
		return false;

	gpu.program = glCreateProgram();
	glAttachShader(gpu.program, vs);
	glAttachShader(gpu.program, fs);
	glLinkProgram(gpu.program);
	glDeleteShader(vs);
	glDeleteShader(fs);

	GLint ok = 0;
	glGetProgramiv(gpu.program, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[512];
		glGetProgramInfoLog(gpu.program, sizeof(log), NULL, log);
		fprintf(stderr, "rainhypr: shader linking failed: %s\n", log);
		return false;
	}

	gpu.a_pos      = glGetAttribLocation(gpu.program, "a_pos");
	gpu.a_uv       = glGetAttribLocation(gpu.program, "a_uv");
	gpu.a_alpha    = glGetAttribLocation(gpu.program, "a_alpha");
	gpu.u_viewport = glGetUniformLocation(gpu.program, "u_viewport");
	gpu.u_tex      = glGetUniformLocation(gpu.program, "u_tex");
	return true;
}

/* ------------------------------------------------------------------ */
/* Texture atlas                                                       */
/* ------------------------------------------------------------------ */

/*
 * Draws an upright drop: head at the bottom centre, tail pointing up. Same
 * gradient as the CPU path uses.
 */
static void draw_atlas_drop(cairo_t *cr, double x, double y,
                            double len, double wid, double a)
{
	cairo_pattern_t *p = cairo_pattern_create_linear(x, y - len, x, y);
	cairo_pattern_add_color_stop_rgba(p, 0.0, cfg.r, cfg.g, cfg.b, 0.0);
	cairo_pattern_add_color_stop_rgba(p, 0.6, cfg.r, cfg.g, cfg.b, a * 0.45);
	cairo_pattern_add_color_stop_rgba(p, 1.0, cfg.r, cfg.g, cfg.b, a);
	cairo_set_source(cr, p);
	cairo_set_line_width(cr, wid);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, x, y - len);
	cairo_line_to(cr, x, y);
	cairo_stroke(cr);
	cairo_pattern_destroy(p);
}

static bool build_atlas(void)
{
	/* Layout: drops side by side, splash last. */
	int x_off[NBUCKETS + 1];
	int cell_w[NBUCKETS + 1], cell_h[NBUCKETS + 1];
	int total_w = 0, total_h = 0;

	for (int b = 0; b < NBUCKETS; b++) {
		double z = bucket_z(b);
		double len = drop_len(z) * ATLAS_SS;
		double wid = fmax(1.0, drop_width(z) * ATLAS_SS);
		cell_w[b] = (int)ceil(wid) + 4;
		cell_h[b] = cfg.snow ? cell_w[b] : (int)ceil(len + wid) + 4;
		x_off[b] = total_w;
		total_w += cell_w[b];
		if (cell_h[b] > total_h)
			total_h = cell_h[b];
	}
	cell_w[NBUCKETS] = cell_h[NBUCKETS] = SPLASH_R * 2 + 4;
	x_off[NBUCKETS] = total_w;
	total_w += cell_w[NBUCKETS];
	if (cell_h[NBUCKETS] > total_h)
		total_h = cell_h[NBUCKETS];

	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
	                                                total_w, total_h);
	cairo_t *cr = cairo_create(cs);
	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	for (int b = 0; b < NBUCKETS; b++) {
		double z = bucket_z(b);
		double len = drop_len(z) * ATLAS_SS;
		double wid = fmax(1.0, drop_width(z) * ATLAS_SS);

		/* Opacity comes from the shader, so the atlas is drawn fully opaque. */
		if (cfg.snow)
			draw_flake(cr, x_off[b] + cell_w[b] / 2.0, cell_h[b] / 2.0,
			           len, 1.0);
		else
			draw_atlas_drop(cr, x_off[b] + cell_w[b] / 2.0, cell_h[b] - 2.0,
			                len, wid, 1.0);

		gpu.drops[b].u0 = (float)x_off[b] / total_w;
		gpu.drops[b].u1 = (float)(x_off[b] + cell_w[b]) / total_w;
		gpu.drops[b].v0 = 0.0f;
		gpu.drops[b].v1 = (float)cell_h[b] / total_h;
		gpu.drops[b].w = (float)cell_w[b] / ATLAS_SS;
		gpu.drops[b].h = (float)cell_h[b] / ATLAS_SS;
	}

	/* Splash arc: upper half, unflattened (the quad size does that). */
	double sx = x_off[NBUCKETS] + cell_w[NBUCKETS] / 2.0;
	double sy = cell_h[NBUCKETS] / 2.0;
	cairo_set_source_rgba(cr, cfg.r, cfg.g, cfg.b, 1.0);
	cairo_set_line_width(cr, 1.1 * ATLAS_SS);
	cairo_new_path(cr);
	cairo_arc(cr, sx, sy, SPLASH_R, M_PI, 2.0 * M_PI);
	cairo_stroke(cr);

	gpu.splash.u0 = (float)x_off[NBUCKETS] / total_w;
	gpu.splash.u1 = (float)(x_off[NBUCKETS] + cell_w[NBUCKETS]) / total_w;
	gpu.splash.v0 = 0.0f;
	gpu.splash.v1 = (float)cell_h[NBUCKETS] / total_h;
	gpu.splash.w = (float)cell_w[NBUCKETS];
	gpu.splash.h = (float)cell_h[NBUCKETS];

	cairo_destroy(cr);
	cairo_surface_flush(cs);

	/*
	 * Cairo's ARGB32 is BGRA in native byte order while the format GLES2
	 * guarantees is RGBA, so the channels are swapped once here.
	 */
	int stride = cairo_image_surface_get_stride(cs);
	const uint32_t *src = (const uint32_t *)cairo_image_surface_get_data(cs);
	uint8_t *rgba = malloc((size_t)total_w * total_h * 4);
	if (!rgba) {
		cairo_surface_destroy(cs);
		return false;
	}
	for (int y = 0; y < total_h; y++) {
		const uint32_t *row = src + (size_t)y * (stride / 4);
		uint8_t *out = rgba + (size_t)y * total_w * 4;
		for (int x = 0; x < total_w; x++) {
			uint32_t p = row[x];
			out[x * 4 + 0] = (p >> 16) & 0xff;   /* R */
			out[x * 4 + 1] = (p >> 8) & 0xff;    /* G */
			out[x * 4 + 2] = p & 0xff;           /* B */
			out[x * 4 + 3] = (p >> 24) & 0xff;   /* A */
		}
	}

	glGenTextures(1, &gpu.texture);
	glBindTexture(GL_TEXTURE_2D, gpu.texture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, total_w, total_h, 0,
	             GL_RGBA, GL_UNSIGNED_BYTE, rgba);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

	free(rgba);
	cairo_surface_destroy(cs);
	return true;
}

/*
 * Switching between rain and snow changes every cell in the atlas. The
 * rebuild needs a current GL context, which only exists inside a render, so
 * this just marks it and gpu_render does the work.
 */
void gpu_invalidate_atlas(void)
{
	gpu.atlas_stale = true;
}

/* ------------------------------------------------------------------ */
/* Alustus                                                             */
/* ------------------------------------------------------------------ */

bool gpu_init(struct wl_display *display)
{
	static const EGLint config_attribs[] = {
		EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE,        8,
		EGL_GREEN_SIZE,      8,
		EGL_BLUE_SIZE,       8,
		EGL_ALPHA_SIZE,      8,   /* transparency is the whole point */
		EGL_NONE,
	};
	static const EGLint ctx_attribs[] = {
		EGL_CONTEXT_CLIENT_VERSION, 2,
		EGL_NONE,
	};

	gpu.dpy = eglGetDisplay((EGLNativeDisplayType)display);
	if (gpu.dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, "rainhypr: could not get an EGL display\n");
		return false;
	}
	if (!eglInitialize(gpu.dpy, NULL, NULL)) {
		fprintf(stderr, "rainhypr: eglInitialize failed\n");
		return false;
	}
	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		fprintf(stderr, "rainhypr: eglBindAPI failed\n");
		return false;
	}

	EGLint n = 0;
	if (!eglChooseConfig(gpu.dpy, config_attribs, &gpu.config, 1, &n) || n < 1) {
		fprintf(stderr, "rainhypr: no suitable EGL config found "
		                "(an alpha channel is required)\n");
		return false;
	}

	gpu.ctx = eglCreateContext(gpu.dpy, gpu.config, EGL_NO_CONTEXT, ctx_attribs);
	if (gpu.ctx == EGL_NO_CONTEXT) {
		fprintf(stderr, "rainhypr: could not create an EGL context\n");
		return false;
	}

	/*
	 * The program and the texture need a current context, which without a
	 * surface requires the surfaceless extension, so they are built when the
	 * first surface appears.
	 */
	gpu.ready = true;
	return true;
}

static bool gpu_lazy_setup(void)
{
	if (gpu.program)
		return true;
	if (!build_program() || !build_atlas())
		return false;

	glGenBuffers(1, &gpu.vbo);
	glDisable(GL_DEPTH_TEST);
	glEnable(GL_BLEND);
	/* Both the atlas and the alpha factor are premultiplied. */
	glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	return true;
}

void gpu_fini(void)
{
	if (!gpu.ready)
		return;
	if (gpu.ctx != EGL_NO_CONTEXT) {
		eglMakeCurrent(gpu.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		eglDestroyContext(gpu.dpy, gpu.ctx);
	}
	eglTerminate(gpu.dpy);
	eglReleaseThread();
	free(gpu.verts);
	gpu.verts = NULL;
	gpu.vert_cap = 0;
	gpu.ready = false;
}

/* ------------------------------------------------------------------ */
/* Surfaces                                                            */
/* ------------------------------------------------------------------ */

bool gpu_surface_init(struct surface *s)
{
	if (!gpu.ready)
		return false;

	int w = s->width * s->scale, h = s->height * s->scale;
	if (w <= 0 || h <= 0)
		return false;

	struct gpu_surface *g = calloc(1, sizeof(*g));
	if (!g)
		return false;

	g->egl_window = wl_egl_window_create(s->wl_surface, w, h);
	if (!g->egl_window) {
		free(g);
		return false;
	}

	g->egl_surface = eglCreateWindowSurface(gpu.dpy, gpu.config,
	                                        (EGLNativeWindowType)g->egl_window,
	                                        NULL);
	if (g->egl_surface == EGL_NO_SURFACE) {
		fprintf(stderr, "rainhypr: could not create an EGL surface\n");
		wl_egl_window_destroy(g->egl_window);
		free(g);
		return false;
	}
	g->width = w;
	g->height = h;

	if (!eglMakeCurrent(gpu.dpy, g->egl_surface, g->egl_surface, gpu.ctx)) {
		fprintf(stderr, "rainhypr: eglMakeCurrent failed\n");
		eglDestroySurface(gpu.dpy, g->egl_surface);
		wl_egl_window_destroy(g->egl_window);
		free(g);
		return false;
	}

	/* Timing comes from frame callbacks, so the swap must not block. */
	eglSwapInterval(gpu.dpy, 0);

	if (!gpu_lazy_setup()) {
		eglDestroySurface(gpu.dpy, g->egl_surface);
		wl_egl_window_destroy(g->egl_window);
		free(g);
		return false;
	}

	s->gpu = g;
	return true;
}

void gpu_surface_fini(struct surface *s)
{
	if (!s->gpu)
		return;
	eglMakeCurrent(gpu.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(gpu.dpy, s->gpu->egl_surface);
	wl_egl_window_destroy(s->gpu->egl_window);
	free(s->gpu);
	s->gpu = NULL;
}

void gpu_surface_resize(struct surface *s)
{
	if (!s->gpu)
		return;
	int w = s->width * s->scale, h = s->height * s->scale;
	if (w == s->gpu->width && h == s->gpu->height)
		return;
	wl_egl_window_resize(s->gpu->egl_window, w, h, 0, 0);
	s->gpu->width = w;
	s->gpu->height = h;
}

/* ------------------------------------------------------------------ */
/* Drawing                                                             */
/* ------------------------------------------------------------------ */

static bool verts_reserve(int count)
{
	if (count <= gpu.vert_cap)
		return true;
	int cap = gpu.vert_cap ? gpu.vert_cap : 4096;
	while (cap < count)
		cap *= 2;
	float *v = realloc(gpu.verts, (size_t)cap * VERT_FLOATS * sizeof(float));
	if (!v)
		return false;
	gpu.verts = v;
	gpu.vert_cap = cap;
	return true;
}

static float *put_vertex(float *p, float x, float y, float u, float v, float a)
{
	p[0] = x; p[1] = y; p[2] = u; p[3] = v; p[4] = a;
	return p + VERT_FLOATS;
}

/*
 * Appends a quad as two triangles. Local axes: (ex, ey) points "right" and
 * (fx, fy) points "down" along the drop. The origin is the head.
 */
static float *put_quad(float *p, const struct atlas_item *it,
                       float cx, float cy, float hw, float top, float bottom,
                       float ex, float ey, float fx, float fy, float alpha)
{
	float x0 = cx + (-hw) * ex + top * fx, y0 = cy + (-hw) * ey + top * fy;
	float x1 = cx + ( hw) * ex + top * fx, y1 = cy + ( hw) * ey + top * fy;
	float x2 = cx + ( hw) * ex + bottom * fx, y2 = cy + ( hw) * ey + bottom * fy;
	float x3 = cx + (-hw) * ex + bottom * fx, y3 = cy + (-hw) * ey + bottom * fy;

	p = put_vertex(p, x0, y0, it->u0, it->v0, alpha);
	p = put_vertex(p, x1, y1, it->u1, it->v0, alpha);
	p = put_vertex(p, x2, y2, it->u1, it->v1, alpha);
	p = put_vertex(p, x0, y0, it->u0, it->v0, alpha);
	p = put_vertex(p, x2, y2, it->u1, it->v1, alpha);
	p = put_vertex(p, x3, y3, it->u0, it->v1, alpha);
	return p;
}

bool gpu_render(struct surface *s)
{
	if (!s->gpu || !gpu.ready)
		return false;

	if (!eglMakeCurrent(gpu.dpy, s->gpu->egl_surface, s->gpu->egl_surface,
	                    gpu.ctx))
		return false;

	if (gpu.atlas_stale && gpu.program) {
		gpu.atlas_stale = false;
		glDeleteTextures(1, &gpu.texture);
		gpu.texture = 0;
		if (!build_atlas())
			return false;
	}

	int bw = s->gpu->width, bh = s->gpu->height;
	glViewport(0, 0, bw, bh);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	int live_splashes = 0;
	if (cfg.splash) {
		for (int i = 0; i < MAX_SPLASHES; i++)
			if (s->splashes[i].alive)
				live_splashes++;
	}

	int quads = s->drop_count + live_splashes;
	if (quads > 0) {
		if (!verts_reserve(quads * 6))
			return false;

		/* Every drop shares one angle: vx/vy = wind * 0.55. Flakes are
		 * round and upright, so they keep the unrotated axes. */
		double fx = 0.0, fy = 1.0;
		if (!cfg.snow) {
			double wind = wind_at(s->clock);
			fx = wind * 0.55;
			double m = hypot(fx, fy);
			fx /= m; fy /= m;
		}
		double ex = fy, ey = -fx;   /* perpendicular */

		float sc = (float)s->scale;
		float *p = gpu.verts;

		for (int i = 0; i < s->drop_count; i++) {
			const struct drop *d = &s->drops[i];
			const struct atlas_item *it = &gpu.drops[d->bucket];

			/*
			 * A drop's head sits at the cell bottom, so its quad
			 * extends upward from the position. A flake sits in the
			 * middle of its cell, so its quad straddles it.
			 */
			float top    = cfg.snow ? it->h * sc * -0.5f : -it->h * sc;
			float bottom = cfg.snow ? it->h * sc *  0.5f : 0.0f;

			p = put_quad(p, it,
			             (float)d->x * sc, (float)d->y * sc,
			             it->w * sc * 0.5f, top, bottom,
			             (float)ex, (float)ey, (float)fx, (float)fy,
			             (float)drop_alpha(d->z));
		}

		if (cfg.splash) {
			for (int i = 0; i < MAX_SPLASHES; i++) {
				const struct splash *sp = &s->splashes[i];
				if (!sp->alive)
					continue;

				/* The arc in the atlas fills a radius of SPLASH_R. */
				float k = (float)(sp->r * gpu.splash.w / (SPLASH_R * 2.0));
				float a = (float)(sp->life * sp->life * 0.5 * cfg.alpha);

				p = put_quad(p, &gpu.splash,
				             (float)sp->x * sc, (float)sp->y * sc,
				             k * sc, -k * 0.42f * sc, k * 0.42f * sc,
				             1.0f, 0.0f, 0.0f, 1.0f, a);
			}
		}

		int verts = (int)((p - gpu.verts) / VERT_FLOATS);

		glUseProgram(gpu.program);
		glUniform2f(gpu.u_viewport, (float)bw, (float)bh);
		glUniform1i(gpu.u_tex, 0);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, gpu.texture);

		glBindBuffer(GL_ARRAY_BUFFER, gpu.vbo);
		glBufferData(GL_ARRAY_BUFFER,
		             (GLsizeiptr)verts * VERT_FLOATS * sizeof(float),
		             gpu.verts, GL_STREAM_DRAW);

		GLsizei stride = VERT_FLOATS * sizeof(float);
		glEnableVertexAttribArray(gpu.a_pos);
		glVertexAttribPointer(gpu.a_pos, 2, GL_FLOAT, GL_FALSE, stride,
		                      (void *)0);
		glEnableVertexAttribArray(gpu.a_uv);
		glVertexAttribPointer(gpu.a_uv, 2, GL_FLOAT, GL_FALSE, stride,
		                      (void *)(2 * sizeof(float)));
		glEnableVertexAttribArray(gpu.a_alpha);
		glVertexAttribPointer(gpu.a_alpha, 1, GL_FLOAT, GL_FALSE, stride,
		                      (void *)(4 * sizeof(float)));

		glDrawArrays(GL_TRIANGLES, 0, verts);
	}

	/* eglSwapBuffers attaches the buffer and commits the surface. */
	return eglSwapBuffers(gpu.dpy, s->gpu->egl_surface) == EGL_TRUE;
}

/* Blank the surface: used when the rain is switched off from the tray. */
bool gpu_clear(struct surface *s)
{
	if (!s->gpu || !gpu.ready)
		return false;

	if (!eglMakeCurrent(gpu.dpy, s->gpu->egl_surface, s->gpu->egl_surface,
	                    gpu.ctx))
		return false;

	glViewport(0, 0, s->gpu->width, s->gpu->height);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	return eglSwapBuffers(gpu.dpy, s->gpu->egl_surface) == EGL_TRUE;
}
