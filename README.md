# rainhypr

A rain animation over the desktop wallpaper on Wayland. Written in C; the
window is created with the `wlr-layer-shell` protocol, so it works on
Hyprland, sway and other wlroots-based compositors.

There are two drawing backends. **GPU** (EGL and OpenGL ES 2) is the default
and roughly eight times lighter on a 4K display. **CPU** (cairo plus a custom
blitter, drawing into shared memory) is the fallback: it takes over
automatically when EGL is unavailable, and `--cpu` forces it.

By default the surface sits in the **bottom** layer: above the wallpaper but
below every window. Its input region is empty, so pointer clicks and keyboard
events pass straight through to the desktop.

## Features

- Depth: drops vary in speed, length, thickness and opacity, which produces a
  parallax effect.
- Wind and gusts: the slant varies smoothly as the sum of two sine waves at
  different rates.
- Splashes along the bottom edge.
- Multi-monitor support — each output gets its own surface, and HiDPI scaling
  is read from the output's `wl_output` scale.
- Outputs can be plugged and unplugged while running; surfaces are created and
  torn down automatically.

## Building

Dependencies: a C compiler, `pkg-config`, `wayland-scanner`,
`wayland-protocols`, and the development headers for wayland-client,
wayland-egl, cairo, EGL and OpenGL ES 2.

Arch:

```sh
sudo pacman -S base-devel wayland wayland-protocols cairo mesa
```

Debian / Ubuntu:

```sh
sudo apt install build-essential pkg-config libwayland-dev libwayland-bin \
                 wayland-protocols libcairo2-dev libegl-dev libgles-dev
```

On releases older than Debian 11 / Ubuntu 20.04, `libegl-dev` and `libgles-dev`
are named `libegl1-mesa-dev` and `libgles2-mesa-dev`.

Then:

```sh
make
```

If a dependency is missing, `make` says which one and which package provides
it rather than failing on a missing header.

The layer shell protocol XML ships in `protocols/`, so no separate
`wlr-protocols` package is needed. `xdg-shell.xml` comes from
`wayland-protocols`; the Makefile finds it via `pkg-config` and falls back to
the usual system prefixes. If it lives somewhere else, point at it directly:

```sh
make WL_PROTO_DIR=/path/to/wayland-protocols
```

Installing (optional):

```sh
sudo make install        # /usr/local/bin/rainhypr
```

## Usage

```sh
./rainhypr
```

| Option | Meaning |
| --- | --- |
| `-n, --drops N` | number of drops (default derived from density) |
| `-D, --density N` | drops per megapixel, default 320 |
| `-s, --speed N` | speed multiplier, default 1.0 |
| `-w, --wind N` | wind slant −1…1, default 0.12 |
| `-g, --gust N` | gust strength, default 0.35 |
| `-a, --alpha N` | opacity 0…1, default 1.0 |
| `-c, --color RRGGBB` | drop colour, default `B8D1F2` |
| `-f, --fps N` | frame rate cap, default the output refresh rate |
| `-l, --layer NAME` | `background`, `bottom`, `top` or `overlay` |
| `-o, --output NAME` | restrict to this output, e.g. `HDMI-A-2` |
| `-S, --no-splash` | no splashes |
| `--cpu` | draw in software (the GPU is used by default) |
| `--scale N` | draw resolution: `1` = lightest, `0` = output scale (`--cpu` only) |
| `--damage MODE` | `full`, `tiles` or `rects` — see performance (`--cpu` only) |
| `--bench` | measure CPU drawing speed with no compositor involved |

Quit with `Ctrl-C` or `SIGTERM`.

### Examples

```sh
# A subtle drizzle
./rainhypr -D 140 -s 0.7 -a 0.55 -w 0.05 -g 0.15

# Downpour with a crosswind
./rainhypr -D 700 -s 1.6 -w 0.45 -g 0.5

# Light CPU load on a large 4K display
./rainhypr -f 30 -D 180

# Green "matrix" rain on one monitor only
./rainhypr -c 66FF99 -o DP-1
```

## Autostart

In Hyprland's `hyprland.conf`:

```
exec-once = rainhypr
```

If you use a wallpaper daemon (hyprpaper, swww, swaybg, or your shell's own
wallpaper), leave rainhypr in the **bottom** layer. The stacking order is then
correct regardless of startup order.

## Performance

Measured at 3840×2160 @60 Hz, scale 2, Intel Core Ultra 7 255H (integrated Arc
graphics), at the default density of 663 drops. Percentages are shares of
**one** core, and Hyprland's own idle baseline (1.5 %) is included:

| Settings | rainhypr | Hyprland | total |
| --- | --- | --- | --- |
| **defaults (GPU)** | **0.5 %** | **4.0 %** | **4.5 %** |
| GPU, `--fps 30` | 0.1 % | 4.0 % | 4.1 % |
| GPU, `-D 800` | 0.6 % | 4.3 % | 5.0 % |
| `--cpu` | 15.3 % | 21.5 % | 37 % |
| `--cpu --fps 30` | 4.5 % | 4.6 % | 9 % |
| `--cpu --scale 1` | 2.0 % | 6.1 % | 8 % |

GPU drawing removes both our own rasterisation work and the 33 MB buffer
upload the compositor otherwise does every frame. The number of drops barely
matters there — `-D 800` (more than double the density) costs the same.

In CPU mode the useful knobs, in order of effect, are `--scale 1` (draws at
logical resolution and lets the compositor scale it up; streaks soften a
little), `--fps 30`, `-D 160` and `-S`.

The breakdown of CPU drawing alone, with no compositor involved:

```sh
./rainhypr --bench
```

### Damage strategy

`--damage` tells the compositor which part of the surface changed. The options,
measured on the same machine:

| Mode | rainhypr | Hyprland | total |
| --- | --- | --- | --- |
| `full` (default) | 15 % | 22 % | 37 % |
| `tiles` | 17 % | 31 % | 48 % |
| `rects` | 9 % | 90 % | 99 % |

Even though the rain touches only about 6 % of the screen area, merging
hundreds of small regions is clearly more expensive for Hyprland than one
full-screen region. Other compositors may behave differently, which is why the
options are configurable.

`--damage` and `--bench` apply to CPU mode only; in GPU mode `eglSwapBuffers`
takes care of updating the surface.

## Layout

```
src/rainhypr.h   shared types and configuration
src/rainhypr.c   Wayland setup, physics and CPU drawing
src/gpu.c        EGL and OpenGL ES 2 drawing
protocols/       wlr-layer-shell-unstable-v1.xml
Makefile         wayland-scanner code generation and the build
```

Double buffering: each surface allocates two ARGB8888 buffers from a single
`wl_shm_pool`, and the `wl_buffer.release` event says when a buffer may be
drawn into again. Timing comes from `wl_surface.frame` callbacks, so the
animation stays in step with the display refresh and costs no CPU while the
screen is off.

### Why drops are drawn as sprites

The straightforward implementation draws every drop as its own cairo stroke
with its own gradient. Measured, that cost **19.6 ms per frame**, about 30 µs
per drop — almost all of it cairo's per-stroke overhead rather than pixel work.

Drops are now quantised into 16 depth buckets. Each bucket is drawn once with
cairo into a finished small image, and the drops are copied to the screen by a
custom premultiplied-alpha blitter that skips transparent pixels. A frame
costs 16 cairo strokes instead of hundreds, and all strokes share one angle
because horizontal velocity is always the same fraction of vertical velocity.

On top of that, each buffer remembers where it was drawn into last time, so
clearing touches only those regions rather than the whole screen.

Measured effect (3840×2160, 663 drops):

| Stage | before | after |
| --- | --- | --- |
| clear | 2.26 ms | 0.22 ms |
| drops | 19.56 ms | 0.90 ms |
| splashes | 0.49 ms | 0.33 ms |
| **total** | **22.3 ms** | **1.44 ms** |

### How GPU mode works

The drops go out as a single `glDrawArrays` call. All 16 depth buckets and the
splash arc live in one texture atlas, drawn once at startup with cairo at four
times the resolution. Drops sit in the atlas upright, and the wind slant is
applied by rotating the quad at the vertex level — which is why the atlas never
has to be rebuilt when the wind changes.

The atlas is premultiplied alpha, so blending is `GL_ONE,
GL_ONE_MINUS_SRC_ALPHA` and opacity arrives as a vertex attribute that the
fragment colour is multiplied by.

Timing still comes from `wl_surface.frame` callbacks: `eglSwapInterval` is 0 so
that `eglSwapBuffers` does not block, and the frame callback is requested
before the swap so that both end up in the same commit.

If EGL is unavailable, the program reports why and switches to CPU drawing. The
same happens if EGL surface creation or drawing fails later on: the surfaces
move to shared memory mid-run and the rain does not stop.
