/*
 * rainhypr - StatusNotifierItem tray icon.
 *
 * Wayland has no tray protocol; a tray icon is a D-Bus object implementing
 * org.kde.StatusNotifierItem, registered with whatever StatusNotifierWatcher
 * the desktop shell provides. Left-clicking it calls Activate, which is where
 * the rain gets switched on and off.
 *
 * SNI has no menu of its own. A right click makes the host open whatever
 * com.canonical.dbusmenu object the item's Menu property points at, so the
 * rain/snow choice lives in a second D-Bus object exported beside the icon.
 *
 * The whole file compiles to nothing without libsystemd (sd-bus), so a build
 * on a system that lacks it behaves exactly as before, minus the icon.
 */

#define _GNU_SOURCE

#include "rainhypr.h"

#ifndef HAVE_TRAY

bool tray_init(void) { return false; }
void tray_fini(void) {}
int tray_fd(void) { return -1; }
short tray_events(void) { return 0; }
void tray_dispatch(void) {}
void tray_update(void) {}

#else

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <systemd/sd-bus.h>

#define ITEM_PATH "/StatusNotifierItem"
#define ITEM_IFACE "org.kde.StatusNotifierItem"
#define WATCHER_NAME "org.kde.StatusNotifierWatcher"
#define WATCHER_PATH "/StatusNotifierWatcher"

/*
 * The right-click menu. SNI itself has no menu; hosts look for a
 * com.canonical.dbusmenu object named by the item's Menu property and drive
 * that instead, so the menu is a second D-Bus object living beside the icon.
 */
#define MENU_PATH "/MenuBar"
#define MENU_IFACE "com.canonical.dbusmenu"

enum {
	MENU_ROOT = 0,
	MENU_RAIN,
	MENU_SNOW,
	MENU_SEP1,
	MENU_ENABLED,
	MENU_SEP2,
	MENU_QUIT,
};

#define ICON_PX 24

static struct {
	sd_bus *bus;
	sd_bus_slot *slot;
	sd_bus_slot *menu_slot;
	uint32_t menu_revision;
	char name[128];
	/* Non-premultiplied ARGB32, big endian, as the spec asks for. */
	uint8_t icon_on[ICON_PX * ICON_PX * 4];
	uint8_t icon_off[ICON_PX * ICON_PX * 4];
} tray;

/* ------------------------------------------------------------------ */
/* Icon                                                                */
/* ------------------------------------------------------------------ */

/*
 * cairo hands back premultiplied ARGB32 in host byte order; the spec wants
 * plain ARGB32 in network byte order, so undo both.
 */
static void icon_from_cairo(cairo_surface_t *cs, uint8_t *out)
{
	cairo_surface_flush(cs);
	const uint32_t *src = (const uint32_t *)cairo_image_surface_get_data(cs);
	int stride32 = cairo_image_surface_get_stride(cs) / 4;

	for (int y = 0; y < ICON_PX; y++) {
		for (int x = 0; x < ICON_PX; x++) {
			uint32_t p = src[y * stride32 + x];
			uint32_t a = (p >> 24) & 0xff;
			uint32_t r = (p >> 16) & 0xff;
			uint32_t g = (p >> 8) & 0xff;
			uint32_t b = p & 0xff;

			if (a != 0 && a != 255) {
				r = r * 255 / a;
				g = g * 255 / a;
				b = b * 255 / a;
				r = r > 255 ? 255 : r;
				g = g > 255 ? 255 : g;
				b = b > 255 ? 255 : b;
			}

			uint8_t *o = out + (y * ICON_PX + x) * 4;
			o[0] = (uint8_t)a;
			o[1] = (uint8_t)r;
			o[2] = (uint8_t)g;
			o[3] = (uint8_t)b;
		}
	}
}

/* A drop, in the drop colour when the rain is on and grey when it is off. */
static void icon_draw(uint8_t *out, bool on)
{
	cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
	                                                 ICON_PX, ICON_PX);
	cairo_t *cr = cairo_create(cs);

	cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
	cairo_set_source_rgba(cr, 0, 0, 0, 0);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

	double cx = ICON_PX / 2.0, top = 3.0, bottom = ICON_PX - 4.0;
	double rr = (bottom - top) * 0.42;

	/* Teardrop: a circle at the bottom, tapering to a point at the top. */
	cairo_move_to(cr, cx, top);
	cairo_curve_to(cr, cx + rr, top + (bottom - top) * 0.55,
	                   cx + rr, bottom - rr * 0.2,
	                   cx, bottom);
	cairo_curve_to(cr, cx - rr, bottom - rr * 0.2,
	                   cx - rr, top + (bottom - top) * 0.55,
	                   cx, top);
	cairo_close_path(cr);

	if (on)
		cairo_set_source_rgba(cr, cfg.r, cfg.g, cfg.b, 1.0);
	else
		cairo_set_source_rgba(cr, 0.55, 0.58, 0.62, 0.55);
	cairo_fill_preserve(cr);

	cairo_set_source_rgba(cr, 0, 0, 0, on ? 0.35 : 0.25);
	cairo_set_line_width(cr, 1.0);
	cairo_stroke(cr);

	cairo_destroy(cr);
	icon_from_cairo(cs, out);
	cairo_surface_destroy(cs);
}


/* ------------------------------------------------------------------ */
/* Right-click menu (com.canonical.dbusmenu)                           */
/* ------------------------------------------------------------------ */

struct menu_item {
	int         id;
	const char *label;        /* NULL: a separator */
	const char *toggle;       /* NULL, "radio" or "checkmark" */
};

static const struct menu_item menu_items[] = {
	{ MENU_RAIN,    "Rain",    "radio"     },
	{ MENU_SNOW,    "Snow",    "radio"     },
	{ MENU_SEP1,    NULL,      NULL        },
	{ MENU_ENABLED, "Enabled", "checkmark" },
	{ MENU_SEP2,    NULL,      NULL        },
	{ MENU_QUIT,    "Quit",    NULL        },
};

#define MENU_COUNT ((int)(sizeof(menu_items) / sizeof(menu_items[0])))

/* -1 means "this item has no toggle", which is what the spec asks for. */
static int menu_toggle_state(int id)
{
	switch (id) {
	case MENU_RAIN:    return rain_snow() ? 0 : 1;
	case MENU_SNOW:    return rain_snow() ? 1 : 0;
	case MENU_ENABLED: return rain_enabled() ? 1 : 0;
	default:           return -1;
	}
}

/* One "sv" dict entry, for each of the three value types the menu uses. */
static int dict_str(sd_bus_message *m, const char *key, const char *val)
{
	int r = sd_bus_message_open_container(m, 'e', "sv");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "s", key);
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'v', "s");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "s", val);
	if (r < 0)
		return r;
	r = sd_bus_message_close_container(m);
	if (r < 0)
		return r;
	return sd_bus_message_close_container(m);
}

static int dict_bool(sd_bus_message *m, const char *key, int val)
{
	int r = sd_bus_message_open_container(m, 'e', "sv");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "s", key);
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'v', "b");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "b", val);
	if (r < 0)
		return r;
	r = sd_bus_message_close_container(m);
	if (r < 0)
		return r;
	return sd_bus_message_close_container(m);
}

static int dict_int(sd_bus_message *m, const char *key, int32_t val)
{
	int r = sd_bus_message_open_container(m, 'e', "sv");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "s", key);
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'v', "i");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "i", val);
	if (r < 0)
		return r;
	r = sd_bus_message_close_container(m);
	if (r < 0)
		return r;
	return sd_bus_message_close_container(m);
}

static int append_item_props(sd_bus_message *m, const struct menu_item *it)
{
	int r = sd_bus_message_open_container(m, 'a', "{sv}");
	if (r < 0)
		return r;

	if (!it->label) {
		r = dict_str(m, "type", "separator");
		if (r < 0)
			return r;
	} else {
		r = dict_str(m, "label", it->label);
		if (r < 0)
			return r;
		r = dict_bool(m, "enabled", 1);
		if (r < 0)
			return r;
		r = dict_bool(m, "visible", 1);
		if (r < 0)
			return r;
		if (it->toggle) {
			r = dict_str(m, "toggle-type", it->toggle);
			if (r < 0)
				return r;
			r = dict_int(m, "toggle-state", menu_toggle_state(it->id));
			if (r < 0)
				return r;
		}
	}
	return sd_bus_message_close_container(m);
}

/* One (ia{sv}av) entry. Nothing here has children, so the av stays empty. */
static int append_item(sd_bus_message *m, const struct menu_item *it)
{
	int r = sd_bus_message_open_container(m, 'r', "ia{sv}av");
	if (r < 0)
		return r;
	r = sd_bus_message_append(m, "i", it->id);
	if (r < 0)
		return r;
	r = append_item_props(m, it);
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(m, 'a', "v");
	if (r < 0)
		return r;
	r = sd_bus_message_close_container(m);
	if (r < 0)
		return r;
	return sd_bus_message_close_container(m);
}

static int method_get_layout(sd_bus_message *msg, void *userdata, sd_bus_error *err)
{
	(void)userdata; (void)err;

	int32_t parent = 0, depth = -1;
	int r = sd_bus_message_read(msg, "ii", &parent, &depth);
	if (r < 0)
		return r;
	r = sd_bus_message_skip(msg, "as");
	if (r < 0)
		return r;

	sd_bus_message *reply = NULL;
	r = sd_bus_message_new_method_return(msg, &reply);
	if (r < 0)
		return r;

	r = sd_bus_message_append(reply, "u", tray.menu_revision);
	if (r < 0)
		goto fail;

	/* The root carries the items as its children; nothing nests deeper. */
	r = sd_bus_message_open_container(reply, 'r', "ia{sv}av");
	if (r < 0)
		goto fail;
	r = sd_bus_message_append(reply, "i", MENU_ROOT);
	if (r < 0)
		goto fail;
	r = sd_bus_message_open_container(reply, 'a', "{sv}");
	if (r < 0)
		goto fail;
	r = dict_str(reply, "children-display", "submenu");
	if (r < 0)
		goto fail;
	r = sd_bus_message_close_container(reply);
	if (r < 0)
		goto fail;

	r = sd_bus_message_open_container(reply, 'a', "v");
	if (r < 0)
		goto fail;
	for (int i = 0; i < MENU_COUNT; i++) {
		r = sd_bus_message_open_container(reply, 'v', "(ia{sv}av)");
		if (r < 0)
			goto fail;
		r = append_item(reply, &menu_items[i]);
		if (r < 0)
			goto fail;
		r = sd_bus_message_close_container(reply);
		if (r < 0)
			goto fail;
	}
	r = sd_bus_message_close_container(reply);
	if (r < 0)
		goto fail;
	r = sd_bus_message_close_container(reply);
	if (r < 0)
		goto fail;

	r = sd_bus_send(NULL, reply, NULL);
fail:
	sd_bus_message_unref(reply);
	return r;
}

/* Hosts that ask for properties in bulk rather than taking the whole layout. */
static int method_get_group_properties(sd_bus_message *msg, void *userdata,
                                       sd_bus_error *err)
{
	(void)userdata; (void)err;

	/* The menu is small enough that answering for all of it is simpler
	 * than matching the requested ids, and the spec allows it. */
	int r = sd_bus_message_skip(msg, "ai");
	if (r < 0)
		return r;
	r = sd_bus_message_skip(msg, "as");
	if (r < 0)
		return r;

	sd_bus_message *reply = NULL;
	r = sd_bus_message_new_method_return(msg, &reply);
	if (r < 0)
		return r;

	r = sd_bus_message_open_container(reply, 'a', "(ia{sv})");
	if (r < 0)
		goto fail;
	for (int i = 0; i < MENU_COUNT; i++) {
		r = sd_bus_message_open_container(reply, 'r', "ia{sv}");
		if (r < 0)
			goto fail;
		r = sd_bus_message_append(reply, "i", menu_items[i].id);
		if (r < 0)
			goto fail;
		r = append_item_props(reply, &menu_items[i]);
		if (r < 0)
			goto fail;
		r = sd_bus_message_close_container(reply);
		if (r < 0)
			goto fail;
	}
	r = sd_bus_message_close_container(reply);
	if (r < 0)
		goto fail;

	r = sd_bus_send(NULL, reply, NULL);
fail:
	sd_bus_message_unref(reply);
	return r;
}

static void menu_changed(void)
{
	tray.menu_revision++;
	sd_bus_emit_signal(tray.bus, MENU_PATH, MENU_IFACE, "LayoutUpdated",
	                   "ui", tray.menu_revision, MENU_ROOT);
	tray_update();
}

static void menu_clicked(int32_t id)
{
	switch (id) {
	case MENU_RAIN:    rain_set_snow(false); break;
	case MENU_SNOW:    rain_set_snow(true); break;
	case MENU_ENABLED: rain_set_enabled(!rain_enabled()); break;
	case MENU_QUIT:    rain_quit(); return;   /* nothing left to redraw */
	default:           return;
	}
	menu_changed();
}

static int method_event(sd_bus_message *msg, void *userdata, sd_bus_error *err)
{
	(void)userdata; (void)err;

	int32_t     id = 0;
	const char *ev = NULL;
	int         r  = sd_bus_message_read(msg, "is", &id, &ev);
	if (r < 0)
		return r;
	r = sd_bus_message_skip(msg, "v");
	if (r < 0)
		return r;

	if (ev && strcmp(ev, "clicked") == 0)
		menu_clicked(id);

	return sd_bus_reply_method_return(msg, "");
}

/* The layout never goes stale between opens, so nothing needs updating. */
static int method_about_to_show(sd_bus_message *msg, void *userdata,
                                sd_bus_error *err)
{
	(void)userdata; (void)err;
	return sd_bus_reply_method_return(msg, "b", 0);
}

static int prop_menu_version(sd_bus *bus, const char *path, const char *iface,
                             const char *prop, sd_bus_message *reply,
                             void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
	return sd_bus_message_append(reply, "u", 3);
}

static int prop_menu_string(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply,
                            void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)userdata; (void)err;
	const char *v = strcmp(prop, "Status") == 0 ? "normal" : "ltr";
	return sd_bus_message_append(reply, "s", v);
}

static const sd_bus_vtable menu_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("Version",       "u", prop_menu_version, 0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Status",        "s", prop_menu_string,  0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("TextDirection", "s", prop_menu_string,  0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("GetLayout",          "iias", "u(ia{sv}av)", method_get_layout,           SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("GetGroupProperties", "aias", "a(ia{sv})",   method_get_group_properties, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Event",              "isvu", "",            method_event,                SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("AboutToShow",        "i",    "b",           method_about_to_show,        SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_SIGNAL("LayoutUpdated", "ui", 0),
	SD_BUS_VTABLE_END
};

/* ------------------------------------------------------------------ */
/* Properties                                                          */
/* ------------------------------------------------------------------ */

static int prop_string(sd_bus *bus, const char *path, const char *iface,
                       const char *prop, sd_bus_message *reply,
                       void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)userdata; (void)err;

	const char *v = "";
	if (strcmp(prop, "Category") == 0)
		v = "ApplicationStatus";
	else if (strcmp(prop, "Id") == 0)
		v = "rainhypr";
	else if (strcmp(prop, "Title") == 0)
		v = "rainhypr";
	else if (strcmp(prop, "Status") == 0)
		v = "Active";
	else if (strcmp(prop, "IconName") == 0)
		v = "";           /* the pixmap below is used instead */

	return sd_bus_message_append(reply, "s", v);
}

static int append_pixmap(sd_bus_message *reply, const uint8_t *px)
{
	int r = sd_bus_message_open_container(reply, 'a', "(iiay)");
	if (r < 0)
		return r;
	r = sd_bus_message_open_container(reply, 'r', "iiay");
	if (r < 0)
		return r;
	r = sd_bus_message_append(reply, "ii", ICON_PX, ICON_PX);
	if (r < 0)
		return r;
	r = sd_bus_message_append_array(reply, 'y', px, ICON_PX * ICON_PX * 4);
	if (r < 0)
		return r;
	r = sd_bus_message_close_container(reply);
	if (r < 0)
		return r;
	return sd_bus_message_close_container(reply);
}

static int prop_icon_pixmap(sd_bus *bus, const char *path, const char *iface,
                            const char *prop, sd_bus_message *reply,
                            void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
	return append_pixmap(reply, rain_enabled() ? tray.icon_on : tray.icon_off);
}

static int prop_tooltip(sd_bus *bus, const char *path, const char *iface,
                        const char *prop, sd_bus_message *reply,
                        void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;

	bool on = rain_enabled();
	int r = sd_bus_message_open_container(reply, 'r', "sa(iiay)ss");
	if (r < 0)
		return r;
	r = sd_bus_message_append(reply, "s", "");
	if (r < 0)
		return r;
	r = append_pixmap(reply, on ? tray.icon_on : tray.icon_off);
	if (r < 0)
		return r;
	r = sd_bus_message_append(reply, "ss", "rainhypr",
	                          on ? "Rain is on - click to stop"
	                             : "Rain is off - click to start");
	if (r < 0)
		return r;
	return sd_bus_message_close_container(reply);
}

/* Where the host finds the right-click menu. */
static int prop_menu_path(sd_bus *bus, const char *path, const char *iface,
                          const char *prop, sd_bus_message *reply,
                          void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
	return sd_bus_message_append(reply, "o", MENU_PATH);
}

static int prop_is_menu(sd_bus *bus, const char *path, const char *iface,
                        const char *prop, sd_bus_message *reply,
                        void *userdata, sd_bus_error *err)
{
	(void)bus; (void)path; (void)iface; (void)prop; (void)userdata; (void)err;
	/* false: a left click should reach Activate rather than open a menu. */
	return sd_bus_message_append(reply, "b", 0);
}

/* ------------------------------------------------------------------ */
/* Methods                                                             */
/* ------------------------------------------------------------------ */

static int method_activate(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)userdata; (void)err;
	rain_set_enabled(!rain_enabled());
	tray_update();
	return sd_bus_reply_method_return(m, "");
}

static int method_ignore(sd_bus_message *m, void *userdata, sd_bus_error *err)
{
	(void)userdata; (void)err;
	return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable item_vtable[] = {
	SD_BUS_VTABLE_START(0),
	SD_BUS_PROPERTY("Category",   "s",        prop_string,      0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Id",         "s",        prop_string,      0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Title",      "s",        prop_string,      0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Status",     "s",        prop_string,      0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("IconName",   "s",        prop_string,      0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("IconPixmap", "a(iiay)",  prop_icon_pixmap, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("ToolTip",    "(sa(iiay)ss)", prop_tooltip, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
	SD_BUS_PROPERTY("ItemIsMenu", "b",        prop_is_menu,     0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_PROPERTY("Menu",       "o",        prop_menu_path,   0, SD_BUS_VTABLE_PROPERTY_CONST),
	SD_BUS_METHOD("Activate",          "ii", "", method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("SecondaryActivate", "ii", "", method_activate, SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("ContextMenu",       "ii", "", method_ignore,   SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_METHOD("Scroll",            "is", "", method_ignore,   SD_BUS_VTABLE_UNPRIVILEGED),
	SD_BUS_SIGNAL("NewIcon",    "", 0),
	SD_BUS_SIGNAL("NewToolTip", "", 0),
	SD_BUS_SIGNAL("NewStatus",  "s", 0),
	SD_BUS_VTABLE_END
};

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */
/* ------------------------------------------------------------------ */

bool tray_init(void)
{
	icon_draw(tray.icon_on, true);
	icon_draw(tray.icon_off, false);

	int r = sd_bus_open_user(&tray.bus);
	if (r < 0) {
		fprintf(stderr, "rainhypr: no session bus, tray icon disabled\n");
		return false;
	}

	r = sd_bus_add_object_vtable(tray.bus, &tray.slot, ITEM_PATH, ITEM_IFACE,
	                             item_vtable, NULL);
	if (r >= 0)
		r = sd_bus_add_object_vtable(tray.bus, &tray.menu_slot, MENU_PATH,
		                             MENU_IFACE, menu_vtable, NULL);
	if (r < 0)
		goto fail;

	snprintf(tray.name, sizeof(tray.name),
	         "org.kde.StatusNotifierItem-%d-1", (int)getpid());
	r = sd_bus_request_name(tray.bus, tray.name, 0);
	if (r < 0)
		goto fail;

	sd_bus_error err = SD_BUS_ERROR_NULL;
	r = sd_bus_call_method(tray.bus, WATCHER_NAME, WATCHER_PATH, WATCHER_NAME,
	                       "RegisterStatusNotifierItem", &err, NULL,
	                       "s", tray.name);
	if (r < 0) {
		/* No watcher: the desktop has no tray. Not an error worth dying for. */
		fprintf(stderr, "rainhypr: no status notifier watcher (%s), "
		        "tray icon disabled\n", err.message ? err.message : "?");
		sd_bus_error_free(&err);
		goto fail;
	}
	sd_bus_error_free(&err);
	return true;

fail:
	tray_fini();
	return false;
}

void tray_fini(void)
{
	if (tray.menu_slot)
		tray.menu_slot = sd_bus_slot_unref(tray.menu_slot);
	if (tray.slot)
		tray.slot = sd_bus_slot_unref(tray.slot);
	if (tray.bus)
		tray.bus = sd_bus_flush_close_unref(tray.bus);
}

int tray_fd(void)
{
	return tray.bus ? sd_bus_get_fd(tray.bus) : -1;
}

/*
 * sd_bus_get_events() answers 0 while messages are still sitting in the read
 * queue - its way of saying "process those before you poll again". The caller
 * drains the bus before every poll, so by this point the queue is empty and a
 * 0 means nothing more than "waiting for input". Asking for POLLIN anyway
 * keeps a stale 0 from parking the whole loop on a socket it never watches.
 */
short tray_events(void)
{
	if (!tray.bus)
		return 0;
	int e = sd_bus_get_events(tray.bus);
	return e > 0 ? (short)e : POLLIN;
}

void tray_dispatch(void)
{
	if (!tray.bus)
		return;
	while (sd_bus_process(tray.bus, NULL) > 0)
		;
	sd_bus_flush(tray.bus);
}

/* Tell the host the icon changed, so it redraws without being clicked. */
void tray_update(void)
{
	if (!tray.bus)
		return;
	sd_bus_emit_signal(tray.bus, ITEM_PATH, ITEM_IFACE, "NewIcon", "");
	sd_bus_emit_signal(tray.bus, ITEM_PATH, ITEM_IFACE, "NewToolTip", "");
	sd_bus_flush(tray.bus);
}

#endif /* HAVE_TRAY */
