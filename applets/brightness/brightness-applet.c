/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * MATE Power Manager Brightness Applet
 * Copyright (C) 2006 Benjamin Canou <bookeldor@gmail.com>
 * Copyright (C) 2007 Richard Hughes <richard@hughsie.com>
 * Copyright (C) 2012-2021 MATE Developers
 *
 * Licensed under the GNU General Public License Version 2
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mate-panel-applet.h>
#include <gtk/gtk.h>
#include <glib/gi18n-lib.h>
#include <gdk/gdkkeysyms.h>

#ifdef HAVE_X11
#include <gdk/gdkx.h>
#endif
#include <glib-object.h>
#include <dbus/dbus-glib.h>

#include "gpm-common.h"

#ifdef HAVE_WAYLAND
#include <gdk/gdkwayland.h>
#include <gtk-layer-shell/gtk-layer-shell.h>
#endif /* HAVE_WAYLAND */

#define GPM_TYPE_BRIGHTNESS_APPLET		(gpm_brightness_applet_get_type ())
#define GPM_BRIGHTNESS_APPLET(o)		(G_TYPE_CHECK_INSTANCE_CAST ((o), GPM_TYPE_BRIGHTNESS_APPLET, GpmBrightnessApplet))
#define GPM_BRIGHTNESS_APPLET_CLASS(k)		(G_TYPE_CHECK_CLASS_CAST((k), GPM_TYPE_BRIGHTNESS_APPLET, GpmBrightnessAppletClass))
#define GPM_IS_BRIGHTNESS_APPLET(o)		(G_TYPE_CHECK_INSTANCE_TYPE ((o), GPM_TYPE_BRIGHTNESS_APPLET))
#define GPM_IS_BRIGHTNESS_APPLET_CLASS(k)	(G_TYPE_CHECK_CLASS_TYPE ((k), GPM_TYPE_BRIGHTNESS_APPLET))
#define GPM_BRIGHTNESS_APPLET_GET_CLASS(o)	(G_TYPE_INSTANCE_GET_CLASS ((o), GPM_TYPE_BRIGHTNESS_APPLET, GpmBrightnessAppletClass))

typedef struct{
	MatePanelApplet parent;
	/* applet state */
	gboolean call_worked; /* g-p-m refusing action */
	gboolean popped; /* the popup is shown */
	/* the popup and its widgets */
	GtkWidget *popup, *slider, *btn_plus, *btn_minus;
	GtkWidget *barrier;	/* fullscreen click-catcher behind the popup (Wayland) */
	/* the icon and a cache for size*/
	GdkPixbuf *icon;
	gint icon_width, icon_height;
	/* connection to g-p-m */
	DBusGProxy *proxy;
	DBusGConnection *connection;
	guint bus_watch_id;	/* GDBus name watcher */
	guint poll_id;		/* presence polling fallback */
	gboolean poll_busy;	/* an activation probe is in flight */
	gint64 last_activation;	/* monotonic time of the last activation attempt */
	guint level;
	/* a cache for panel size */
	gint size;
	/* the slider action delaying */
	guint slider_delay_id;
	gboolean slider_dragging;	/* the user is holding the slider */
	guint level_requested;		/* what the user last asked for */
	gint64 settle_until;		/* monotonic, while the daemon catches up */
} GpmBrightnessApplet;

/* The daemon applies a written value through a worker that coalesces requests
 * and pauses ~450 ms between bus operations, so it reports back values the user
 * has already moved past.  Those late reports must not drag the handle back:
 * measured, releasing the slider at 40 made it jump back to 65, the intermediate
 * value the worker happened to send.
 *
 * Until this window expires, a report that does not match what the user asked
 * for is ignored.  Anything after it is accepted, so a real change made by
 * another client (a media key, another applet) still shows up. */
#define GPM_APPLET_SETTLE_US	(2500 * 1000)

typedef struct{
	MatePanelAppletClass	parent_class;
} GpmBrightnessAppletClass;

GType                gpm_brightness_applet_get_type  (void);

#define	GPM_DBUS_SERVICE		"org.mate.PowerManager"
#define	GPM_DBUS_PATH_BACKLIGHT		"/org/mate/PowerManager/Backlight"
#define	GPM_DBUS_INTERFACE_BACKLIGHT	"org.mate.PowerManager.Backlight"

G_DEFINE_TYPE (GpmBrightnessApplet, gpm_brightness_applet, PANEL_TYPE_APPLET)

static void      gpm_applet_get_icon              (GpmBrightnessApplet *applet);
static void      gpm_applet_check_size            (GpmBrightnessApplet *applet);
static gboolean  gpm_applet_draw_cb               (GpmBrightnessApplet *applet);
static void      gpm_applet_change_background_cb  (GpmBrightnessApplet *applet,
						   MatePanelAppletBackgroundType arg1,
						   cairo_pattern_t *arg2, gpointer data);
static void      gpm_applet_theme_change_cb (GtkIconTheme *icon_theme, gpointer data);
static void      gpm_applet_stop_scroll_events_cb (GtkWidget *widget, GdkEvent  *event);
static gboolean  gpm_applet_destroy_popup_cb      (GpmBrightnessApplet *applet);
static void      gpm_applet_update_tooltip        (GpmBrightnessApplet *applet);
static void      gpm_applet_update_popup_level    (GpmBrightnessApplet *applet);
static void      gpm_applet_adjust_brightness     (GpmBrightnessApplet *applet, guint step, gboolean increase);
static gboolean  gpm_applet_plus_cb               (GtkWidget *w, GpmBrightnessApplet *applet);
static gboolean  gpm_applet_minus_cb              (GtkWidget *w, GpmBrightnessApplet *applet);
static gboolean  gpm_applet_key_press_cb          (GtkWidget *popup, GdkEventKey *event, GpmBrightnessApplet *applet);
static gboolean  gpm_applet_scroll_cb             (GpmBrightnessApplet *applet, GdkEventScroll *event);
static gboolean  gpm_applet_slide_cb              (GtkWidget *w, GpmBrightnessApplet *applet);
static void      gpm_applet_create_popup          (GpmBrightnessApplet *applet);
static gboolean  gpm_applet_popup_cb              (GpmBrightnessApplet *applet, GdkEventButton *event);
static void      gpm_applet_dialog_about_cb       (GtkAction *action, gpointer data);
static gboolean  gpm_applet_cb                    (MatePanelApplet *_applet, const gchar *iid, gpointer data);
static void      gpm_applet_destroy_cb            (GtkWidget *widget);

#define GPM_BRIGHTNESS_APPLET_ID		"BrightnessApplet"
#define GPM_BRIGHTNESS_APPLET_FACTORY_ID	"BrightnessAppletFactory"
#define GPM_BRIGHTNESS_APPLET_ICON		"mate-brightness-applet"
#define GPM_BRIGHTNESS_APPLET_ICON_DISABLED	"gpm-brightness-lcd-disabled"
#define GPM_BRIGHTNESS_APPLET_ICON_INVALID	"gpm-brightness-lcd-invalid"
#define GPM_BRIGHTNESS_APPLET_NAME		_("Power Manager Brightness Applet")
#define GPM_BRIGHTNESS_APPLET_DESC		_("Adjusts laptop panel brightness.")
#define MATE_PANEL_APPLET_VERTICAL(p)					\
	 (((p) == MATE_PANEL_APPLET_ORIENT_LEFT) || ((p) == MATE_PANEL_APPLET_ORIENT_RIGHT))

/* The frequency (in milliseconds) at which update the brightness when the UI
 * slider is moved.  A too short value might lead to freezing the UI, and a
 * too long one will seem unresponsive. */
#define GPM_BRIGHTNESS_APPLET_SLIDER_FREQUENCY	100

/* Brightness percentage changes for each input method */
#define GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_BUTTON 1  /* plus/minus buttons in the popup */
#define GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_ARROW 1  /* arrow keys when the popup is open */
#define GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_SCROLL 5  /* scrolling over the indicator icon */
#define GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_PAGE 10  /* page up/down keys when the popup is open */

static gboolean gpm_brightness_applet_dbus_connect (GpmBrightnessApplet *applet);
static void     gpm_applet_get_brightness_async (GpmBrightnessApplet *applet);

/* Asynchronous twin of a GetBrightness call, for the paths that run on the
 * panel's main loop while the daemon may not be listening yet.
 *
 * dbus-glib's synchronous call waits 25 s.  The daemon spends that long - or
 * much longer - inside ddca_init() scanning i2c buses on a monitor that answers
 * no DDC/CI, and it does not process any D-Bus message meanwhile.  Called from
 * the panel, a synchronous GetBrightness therefore froze the WHOLE panel: the
 * tray appeared minutes after login, and at-spi declared the panel unresponsive
 * twice in between.  A bounded async call cannot do that - the worst case is a
 * level that arrives late. */
static void
gpm_applet_get_brightness_done_cb (GObject      *source,
				   GAsyncResult *res,
				   gpointer      data)
{
	GpmBrightnessApplet *applet = data;
	GError   *error = NULL;
	GVariant *reply;
	guint     level = 0;

	reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source), res, &error);
	if (reply != NULL) {
		g_variant_get (reply, "(u)", &level);
		g_variant_unref (reply);
		applet->level = level;
		applet->call_worked = TRUE;
	} else {
		g_debug ("async GetBrightness failed: %s",
			 error != NULL ? error->message : "unknown");
		applet->call_worked = FALSE;
	}
	g_clear_error (&error);

	gpm_applet_update_popup_level (applet);
	gpm_applet_draw_cb (applet);

	g_object_unref (applet);
}

static void
gpm_applet_get_brightness_async (GpmBrightnessApplet *applet)
{
	GDBusConnection *bus;

	bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
	if (bus == NULL)
		return;

	g_dbus_connection_call (bus,
				GPM_DBUS_SERVICE,
				GPM_DBUS_PATH_BACKLIGHT,
				GPM_DBUS_INTERFACE_BACKLIGHT,
				"GetBrightness",
				NULL,
				G_VARIANT_TYPE ("(u)"),
				G_DBUS_CALL_FLAGS_NONE,
				3000,          /* never 25 s on the panel's loop */
				NULL,
				gpm_applet_get_brightness_done_cb,
				g_object_ref (applet));
	g_object_unref (bus);
}

/* The proxy is created once at start-up, and start-up usually loses the race
 * against the lazily activated daemon: the proxy stays NULL and every call
 * silently does nothing while the slider keeps moving.  Retry on demand.
 *
 * On demand, not blindly: dbus-glib's default call timeout is 25 s and the
 * connect is synchronous ON THE PANEL'S MAIN LOOP.  At login the daemon is
 * still scanning its buses, so an unconditional attempt froze the whole panel -
 * measured as four stalls in a row (~100 s) before the tray appeared at all,
 * with at-spi giving up on the "unresponsive" panel in between.  So ask the bus
 * first, cheaply, and only go near dbus-glib when somebody owns the name. */
static gboolean
gpm_applet_ensure_connected (GpmBrightnessApplet *applet)
{
	GDBusConnection *bus;
	GVariant        *reply;
	gboolean         has_owner = FALSE;

	if (applet->proxy != NULL)
		return TRUE;

	bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
	if (bus == NULL)
		return FALSE;

	reply = g_dbus_connection_call_sync (bus,
					     "org.freedesktop.DBus",
					     "/org/freedesktop/DBus",
					     "org.freedesktop.DBus",
					     "NameHasOwner",
					     g_variant_new ("(s)", GPM_DBUS_SERVICE),
					     G_VARIANT_TYPE ("(b)"),
					     G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
	if (reply != NULL) {
		g_variant_get (reply, "(b)", &has_owner);
		g_variant_unref (reply);
	}
	g_object_unref (bus);

	if (!has_owner)
		return FALSE;

	return gpm_brightness_applet_dbus_connect (applet);
}

static gboolean
gpm_applet_set_brightness (GpmBrightnessApplet *applet)
{
	gboolean ret;

	if (!gpm_applet_ensure_connected (applet)) {
		g_warning ("not connected");
		return FALSE;
	}

	/* Fire and forget: the applet can be an in-process module now, and a
	 * synchronous call would freeze the whole panel while the daemon talks
	 * DDC/CI to the monitor.  The resulting value comes back through
	 * BrightnessChanged. */
	dbus_g_proxy_call_no_reply (applet->proxy, "SetBrightness",
				    G_TYPE_UINT, applet->level,
				    G_TYPE_INVALID);
	/* Remember what was asked for and how long the daemon may take to settle:
	 * reports that disagree before then are intermediate values on their way
	 * to this one, not the user changing their mind. */
	applet->level_requested = applet->level;
	applet->settle_until = g_get_monotonic_time () + GPM_APPLET_SETTLE_US;
	ret = TRUE;

	return ret;
}

/**
 * gpm_applet_get_icon:
 * @applet: Brightness applet instance
 *
 * retrieve an icon from stock with a size adapted to panel
 **/
static void
gpm_applet_get_icon (GpmBrightnessApplet *applet)
{
	const gchar *icon;

	/* free */
	if (applet->icon != NULL) {
		g_object_unref (applet->icon);
		applet->icon = NULL;
	}

	if (applet->size <= 2) {
		return;
	}

	/* get icon */
	if (applet->proxy == NULL) {
		icon = GPM_BRIGHTNESS_APPLET_ICON_INVALID;
	} else if (applet->call_worked == FALSE) {
		icon = GPM_BRIGHTNESS_APPLET_ICON_DISABLED;
	} else {
		icon = GPM_BRIGHTNESS_APPLET_ICON;
	}

	applet->icon = gtk_icon_theme_load_icon (gtk_icon_theme_get_default (),
						 icon, applet->size - 2, 0, NULL);

	if (applet->icon == NULL) {
		g_warning ("Cannot find %s!\n", icon);
	} else {
		g_debug ("got icon %s!\n", icon);
		/* update size cache */
		applet->icon_height = gdk_pixbuf_get_height (applet->icon);
		applet->icon_width = gdk_pixbuf_get_width (applet->icon);
	}
}

/**
 * gpm_applet_check_size:
 * @applet: Brightness applet instance
 *
 * check if panel size has changed and applet adapt size
 **/
static void
gpm_applet_check_size (GpmBrightnessApplet *applet)
{
	GtkAllocation allocation;

	/* we don't use the size function here, but the yet allocated size because the
	   size value is false (kind of rounded) */
	gtk_widget_get_allocation (GTK_WIDGET (applet), &allocation);
	if (MATE_PANEL_APPLET_VERTICAL(mate_panel_applet_get_orient (MATE_PANEL_APPLET (applet)))) {
		if (applet->size != allocation.width) {
			applet->size = allocation.width;
			gpm_applet_get_icon (applet);
			gtk_widget_set_size_request (GTK_WIDGET(applet), applet->size, applet->icon_height + 2);
		}
	} else {
		if (applet->size != allocation.height) {
			applet->size = allocation.height;
			gpm_applet_get_icon (applet);
			gtk_widget_set_size_request (GTK_WIDGET(applet), applet->icon_width + 2, applet->size);
		}
	}
}

/**
 * gpm_applet_draw_cb:
 * @applet: Brightness applet instance
 *
 * draws applet content (background + icon)
 **/
static gboolean
gpm_applet_draw_cb (GpmBrightnessApplet *applet)
{
	gint w, h, bg_type;
	GdkRGBA color;
	cairo_t *cr;
	cairo_pattern_t *pattern;
	GtkStyleContext *context;
	GtkAllocation allocation;

	if (gtk_widget_get_window (GTK_WIDGET(applet)) == NULL) {
		return FALSE;
	}

	/* retrieve applet size */
	gpm_applet_get_icon (applet);
	gpm_applet_check_size (applet);
	if (applet->size <= 2) {
		return FALSE;
	}

	/* if no icon, then don't try to display */
	if (applet->icon == NULL) {
		return FALSE;
	}

	gtk_widget_get_allocation (GTK_WIDGET (applet), &allocation);
	w = allocation.width;
	h = allocation.height;

	cr = gdk_cairo_create (gtk_widget_get_window (GTK_WIDGET(applet)));

	/* draw pixmap background */
	bg_type = mate_panel_applet_get_background (MATE_PANEL_APPLET (applet), &color, &pattern);
	if (bg_type == PANEL_PIXMAP_BACKGROUND && !applet->popped) {
		/* fill with given background pixmap */
		cairo_set_source (cr, pattern);
		cairo_rectangle (cr, 0, 0, w, h);
		cairo_fill (cr);
	}

	/* draw color background */
	if (bg_type == PANEL_COLOR_BACKGROUND && !applet->popped) {
		gdk_cairo_set_source_rgba (cr, &color);
		cairo_rectangle (cr, 0, 0, w, h);
		cairo_fill (cr);
	}

	/* fill with selected color if popped */
	if (applet->popped) {
		context = gtk_widget_get_style_context (GTK_WIDGET(applet));
		gtk_style_context_get_color (context, GTK_STATE_FLAG_SELECTED, &color);
		gdk_cairo_set_source_rgba (cr, &color);
		cairo_rectangle (cr, 0, 0, w, h);
		cairo_fill (cr);
	}

	/* draw icon at center */
	gdk_cairo_set_source_pixbuf (cr, applet->icon, (w - applet->icon_width)/2, (h - applet->icon_height)/2);
	cairo_paint (cr);

	cairo_destroy (cr);

	return TRUE;
}

/**
 * gpm_applet_change_background_cb:
 *
 * Enqueues an expose event (don't know why it's not the default behaviour)
 **/
static void
gpm_applet_change_background_cb (GpmBrightnessApplet *applet,
				 MatePanelAppletBackgroundType arg1,
				 cairo_pattern_t *arg2, gpointer data)
{
	gtk_widget_queue_draw (GTK_WIDGET (applet));
}

/**
 * gpm_applet_destroy_popup_cb:
 * @applet: Brightness applet instance
 *
 * destroys the popup (called if orientation has changed)
 **/
static gboolean
gpm_applet_destroy_popup_cb (GpmBrightnessApplet *applet)
{
	if (applet->popup != NULL) {
		gtk_widget_destroy (applet->popup);
		applet->popup = NULL;
		applet->popped = FALSE;
		gpm_applet_update_tooltip (applet);
	}
	if (applet->barrier != NULL) {
		gtk_widget_destroy (applet->barrier);
		applet->barrier = NULL;
	}
	return TRUE;
}

/**
 * gpm_applet_update_tooltip:
 * @applet: Brightness applet instance
 *
 * sets tooltip's content (percentage or disabled)
 **/
static void
gpm_applet_update_tooltip (GpmBrightnessApplet *applet)
{
	gchar *buf = NULL;
	if (applet->popped == FALSE) {
		if (applet->proxy == NULL) {
			buf = g_strdup (_("Cannot connect to mate-power-manager"));
		} else if (applet->call_worked == FALSE) {
			buf = g_strdup (_("Cannot get laptop panel brightness"));
		} else {
			buf = g_strdup_printf (_("LCD brightness : %u%%"), applet->level);
		}
		gtk_widget_set_tooltip_text (GTK_WIDGET(applet), buf);
	} else {
		gtk_widget_set_tooltip_text (GTK_WIDGET(applet), NULL);
	}
	g_free (buf);
}

/**
 * gpm_applet_update_popup_level:
 * @applet: Brightness applet instance
 * @get_hw: set UI value from HW value
 * @set_hw: set HW value from UI value
 *
 * updates popup and hardware level of brightness
 * FALSE FAlSE -> set UI from cached value
 * TRUE  FAlSE -> set UI from HW value
 * TRUE  FALSE -> set HW from UI value, then set UI from HW value
 * FALSE TRUE  -> set HW from UI value
 **/
static void
gpm_applet_update_popup_level (GpmBrightnessApplet *applet)
{
	if (applet->popup != NULL) {
		gtk_widget_set_sensitive (applet->btn_plus, applet->level < 100);
		gtk_widget_set_sensitive (applet->btn_minus, applet->level > 0);
		/* Never move the handle while it is held: the daemon reports the
		 * value back after every write, and with the gamma backend that
		 * answer arrives fast enough to fight the user's drag - the
		 * slider visibly jitters under the pointer. */
		if (!applet->slider_dragging)
			gtk_range_set_value (GTK_RANGE(applet->slider), (guint) applet->level);
	}
	gpm_applet_update_tooltip (applet);
}

/**
 * gpm_applet_adjust_brightness:
 * @applet: Brightness applet instance
 * @step: The percentage to adjust by
 * @increase: Whether to increase (TRUE) or decrease (FALSE)
 *
 * Change brightness by a given percentage, apply via D-Bus,
 * and sync the popup slider if it exists.
 **/
static void
gpm_applet_adjust_brightness (GpmBrightnessApplet *applet, guint step, gboolean increase)
{
	if (increase) {
		applet->level = (applet->level <= 100 - step) ? applet->level + step : 100;
	} else {
		applet->level = (applet->level >= step) ? applet->level - step : 0;
	}
	applet->call_worked = gpm_applet_set_brightness (applet);
	gpm_applet_update_popup_level (applet);
}

/**
 * gpm_applet_plus_cb:
 * @widget: The sending widget (plus button)
 * @applet: Brightness applet instance
 *
 * callback for the plus button
 **/
static gboolean
gpm_applet_plus_cb (GtkWidget *w, GpmBrightnessApplet *applet)
{
	gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_BUTTON, TRUE);
	return TRUE;
}

/**
 * gpm_applet_minus_cb:
 * @widget: The sending widget (minus button)
 * @applet: Brightness applet instance
 *
 * callback for the minus button
 **/
static gboolean
gpm_applet_minus_cb (GtkWidget *w, GpmBrightnessApplet *applet)
{
	gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_BUTTON, FALSE);
	return TRUE;
}

/**
 * gpm_applet_slide_delayed_cb:
 * @data: Brightness applet instance
 *
 * callback for the delayed slider changes, actually performing the DBus call
 **/
static gboolean
gpm_applet_slide_delayed_cb (gpointer data)
{
	GpmBrightnessApplet *applet = data;

	applet->call_worked = gpm_applet_set_brightness (applet);
	gpm_applet_update_popup_level (applet);
	applet->slider_delay_id = 0;

	return FALSE;
}

/**
 * gpm_applet_slide_cb:
 * @widget: The sending widget (slider)
 * @applet: Brightness applet instance
 *
 * callback for the slider
 **/
/* GTK3 has no "is being dragged" query for a range, so track the button. */
static gboolean
gpm_applet_slider_press_cb (GtkWidget *w, GdkEventButton *event, GpmBrightnessApplet *applet)
{
	applet->slider_dragging = TRUE;
	return FALSE;	/* let the range handle the click itself */
}

static gboolean
gpm_applet_slider_release_cb (GtkWidget *w, GdkEventButton *event, GpmBrightnessApplet *applet)
{
	applet->slider_dragging = FALSE;
	/* catch up with whatever the hardware ended up at */
	gpm_applet_update_popup_level (applet);
	return FALSE;
}

static gboolean
gpm_applet_slide_cb (GtkWidget *w, GpmBrightnessApplet *applet)
{
	applet->level = gtk_range_get_value (GTK_RANGE(applet->slider));
	/* we delay applying the new value to improve reactivity, because the
	 * DBus call might be slow (and we don't want to spam the bus either) */
	if (! applet->slider_delay_id)
		applet->slider_delay_id = g_timeout_add (GPM_BRIGHTNESS_APPLET_SLIDER_FREQUENCY,
							 gpm_applet_slide_delayed_cb, applet);
	return TRUE;
}

/**
 * gpm_applet_slide_cb:
 * @applet: Brightness applet instance
 * @event: The key press event
 *
 * callback handling keyboard
 * mainly escape to unpop and arrows to change brightness
 **/
/* Drop the button's pressed/hover look.  EVERY way of closing the popup has to
 * call this: the panel keeps the highlight otherwise, because closing from a
 * key press or a click on the barrier never generates a leave event for the
 * applet button. */
static void
gpm_applet_reset_button (GpmBrightnessApplet *applet)
{
	gtk_widget_unset_state_flags (GTK_WIDGET (applet),
				      GTK_STATE_FLAG_PRELIGHT |
				      GTK_STATE_FLAG_ACTIVE |
				      GTK_STATE_FLAG_SELECTED);
	gtk_widget_queue_draw (GTK_WIDGET (applet));
}

static gboolean
gpm_applet_key_press_cb (GtkWidget *popup, GdkEventKey *event, GpmBrightnessApplet *applet)
{
	switch (event->keyval) {
	case GDK_KEY_KP_Enter:
	case GDK_KEY_ISO_Enter:
	case GDK_KEY_3270_Enter:
	case GDK_KEY_Return:
	case GDK_KEY_space:
	case GDK_KEY_KP_Space:
	case GDK_KEY_Escape:
		/* if yet popped, hide */
		if (applet->popped) {
			gtk_widget_hide (applet->popup);
			applet->popped = FALSE;
			gpm_applet_update_tooltip (applet);
			gpm_applet_reset_button (applet);
			return TRUE;
		} else {
			return FALSE;
		}
		break;
	case GDK_KEY_Page_Up:
		gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_PAGE, TRUE);
		return TRUE;
		break;
	case GDK_KEY_Left:
	case GDK_KEY_Up:
		gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_ARROW, TRUE);
		return TRUE;
		break;
	case GDK_KEY_Page_Down:
		gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_PAGE, FALSE);
		return TRUE;
		break;
	case GDK_KEY_Right:
	case GDK_KEY_Down:
		gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_ARROW, FALSE);
		return TRUE;
		break;
	default:
		return FALSE;
		break;
	}

	return FALSE;
}

/**
 * gpm_applet_scroll_cb:
 * @applet: Brightness applet instance
 * @event: The scroll event
 *
 * callback handling mouse scrolls, either when the applet
 * is not popped and the mouse is over the applet, or when
 * the applet is popped and no matter where the mouse is.
 **/
static gboolean
gpm_applet_scroll_cb (GpmBrightnessApplet *applet, GdkEventScroll *event)
{
	if (event->type == GDK_SCROLL) {
		if (event->direction == GDK_SCROLL_UP) {
			gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_SCROLL, TRUE);
		} else {
			gpm_applet_adjust_brightness (applet, GPM_BRIGHTNESS_APPLET_PERCENT_CHANGE_SCROLL, FALSE);
		}
		return TRUE;
	}

	return FALSE;
}

/**
 * on_popup_button_press:
 * @applet: Brightness applet instance
 * @event: The button press event
 *
 * hide popup on focus loss.
 **/
static gboolean
on_popup_button_press (GtkWidget      *widget,
                       GdkEventButton *event,
                       GpmBrightnessApplet *applet)
{
	GtkWidget *event_widget;

	if (event->type != GDK_BUTTON_PRESS) {
		return FALSE;
	}
	event_widget = gtk_get_event_widget ((GdkEvent *)event);
	g_debug ("Button press: %p dock=%p", event_widget, widget);
	if (event_widget == widget) {
		gtk_widget_hide (applet->popup);
		applet->popped = FALSE;
		gpm_applet_update_tooltip (applet);
		gpm_applet_reset_button (applet);
		return TRUE;
	}

	return FALSE;
}

/* --- backend preferences ------------------------------------------------ */

static gboolean
gpm_applet_backend_available (const gchar *id, const gchar **reason)
{
	GDir *dir;
	const gchar *name;
	gboolean have_plain = FALSE, have_ddcci = FALSE;

	if (g_strcmp0 (id, "gamma") == 0) {
		/* Both backends are reachable from the applet: X11 drives the CRTC
		 * ramp, Wayland goes through wlr-gamma-control.  Do NOT probe the
		 * protocol here - a wl_display_roundtrip() from a panel callback
		 * corrupts GDK's event queue and aborts the panel.  The daemon
		 * decides at apply time and falls back to DDC/CI when the
		 * compositor has no gamma control. */
		*reason = NULL;
		return TRUE;
	}

	if (g_strcmp0 (id, "ddc") == 0) {
		gchar *path = g_find_program_in_path ("ddcutil");

		*reason = path != NULL ? NULL :
			_("ddcutil is not installed, or the monitor does not answer DDC/CI");
		g_free (path);
		return *reason == NULL;
	}

	dir = g_dir_open ("/sys/class/backlight", 0, NULL);
	if (dir == NULL) {
		*reason = _("no backlight device in /sys/class/backlight");
		return FALSE;
	}

	while ((name = g_dir_read_name (dir)) != NULL) {
		if (g_str_has_prefix (name, "ddcci"))
			have_ddcci = TRUE;
		else
			have_plain = TRUE;
	}
	g_dir_close (dir);

	if (g_strcmp0 (id, "notebook") == 0) {
		*reason = have_plain ? NULL :
			_("no built-in backlight: this is not a laptop");
		return have_plain;
	}

	if (g_strcmp0 (id, "kernel") == 0) {
		*reason = have_ddcci ? NULL :
			_("the ddcci kernel module is not loaded, or the device was not created");
		return have_ddcci;
	}

	*reason = NULL;
	return TRUE;
}

static void
gpm_applet_backend_toggled (GtkToggleButton *button, gpointer user_data)
{
	GSettings *settings;
	const gchar *id;

	if (!gtk_toggle_button_get_active (button))
		return;

	id = g_object_get_data (G_OBJECT (button), "backend-id");
	if (id == NULL)
		return;

	settings = g_settings_new ("org.mate.power-manager");
	g_settings_set_string (settings, "brightness-backend", id);
	g_object_unref (settings);
}

static void
gpm_applet_add_backend_row (GtkWidget *list, GtkRadioButton **group,
			    const gchar *id, const gchar *title,
			    const gchar *detail, const gchar *current)
{
	GtkWidget *row, *box, *radio, *labels, *lbl;
	const gchar *reason = NULL;
	gboolean available;
	gchar *text;

	available = gpm_applet_backend_available (id, &reason);
	text = g_strdup (available ? detail : reason);

	row = gtk_list_box_row_new ();
	gtk_list_box_row_set_activatable (GTK_LIST_BOX_ROW (row), FALSE);
	box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_container_set_border_width (GTK_CONTAINER (box), 8);
	gtk_container_add (GTK_CONTAINER (row), box);

	radio = gtk_radio_button_new_with_label_from_widget (*group, title);
	gtk_widget_set_valign (radio, GTK_ALIGN_START);
	gtk_widget_set_sensitive (radio, available);
	g_object_set_data (G_OBJECT (radio), "backend-id", (gpointer) id);
	gtk_box_pack_start (GTK_BOX (box), radio, FALSE, FALSE, 0);
	if (*group == NULL)
		*group = GTK_RADIO_BUTTON (radio);

	if (g_strcmp0 (id, current) == 0)
		gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (radio), TRUE);

	g_signal_connect (radio, "toggled",
			  G_CALLBACK (gpm_applet_backend_toggled), NULL);

	labels = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
	lbl = gtk_label_new (text);
	gtk_label_set_xalign (GTK_LABEL (lbl), 0.0);
	gtk_label_set_line_wrap (GTK_LABEL (lbl), TRUE);
	gtk_label_set_max_width_chars (GTK_LABEL (lbl), 46);
	gtk_style_context_add_class (gtk_widget_get_style_context (lbl),
				     "dim-label");
	gtk_box_pack_start (GTK_BOX (labels), lbl, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX (box), labels, TRUE, TRUE, 0);

	gtk_list_box_insert (GTK_LIST_BOX (list), row, -1);
	g_free (text);
}

static void
gpm_applet_show_preferences (GtkWidget *widget, GpmBrightnessApplet *applet)
{
	GtkWidget *dialog, *content, *list, *lbl, *box;
	GtkRadioButton *group = NULL;
	GSettings *settings;
	gchar *current;

	/* Reached from two places with different signatures: the popup's button
	 * passes the applet as user data, while the panel context menu goes
	 * through a GtkActionEntry, which calls back with (action, user_data)
	 * and supplies no applet - the second argument is NULL there, and
	 * dereferencing it crashed the panel.  The action knows the widget it is
	 * proxying, and that widget is the applet. */
	if (applet == NULL) {
		GSList *proxies = gtk_action_get_proxies (GTK_ACTION (widget));

		if (proxies == NULL ||
		    !GPM_IS_BRIGHTNESS_APPLET (proxies->data))
			return;

		applet = GPM_BRIGHTNESS_APPLET (proxies->data);
	}

	if (!GPM_IS_BRIGHTNESS_APPLET (applet))
		return;

	/* The fullscreen barrier behind the popup swallows every click while it is
	 * mapped, including clicks on this dialog.  Tear the popup down first. */
	if (applet->popup != NULL)
		gtk_widget_hide (applet->popup);
	if (applet->barrier != NULL)
		gtk_widget_hide (applet->barrier);
	applet->popped = FALSE;
	gpm_applet_reset_button (applet);

	settings = g_settings_new ("org.mate.power-manager");
	current = g_settings_get_string (settings, "brightness-backend");

	/* Not modal: a modal grab blocks the panel's own menu while the dialog is
	 * up, which reads as "the desktop froze".  Transient to the panel toplevel
	 * so the compositor keeps it above the panel and places it itself. */
	dialog = gtk_dialog_new_with_buttons (_("Brightness settings"), NULL,
					      0,
					      _("Close"), GTK_RESPONSE_CLOSE,
					      NULL);
	gtk_window_set_type_hint (GTK_WINDOW (dialog), GDK_WINDOW_TYPE_HINT_UTILITY);
	{
		GtkWidget *toplevel = gtk_widget_get_toplevel (GTK_WIDGET (applet));

		if (GTK_IS_WINDOW (toplevel))
			gtk_window_set_transient_for (GTK_WINDOW (dialog),
						      GTK_WINDOW (toplevel));
	}
	gtk_window_set_position (GTK_WINDOW (dialog), GTK_WIN_POS_CENTER);
	gtk_window_set_default_size (GTK_WINDOW (dialog), 440, -1);
	gtk_window_set_resizable (GTK_WINDOW (dialog), FALSE);

	content = gtk_dialog_get_content_area (GTK_DIALOG (dialog));
	box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 10);
	gtk_container_set_border_width (GTK_CONTAINER (box), 12);
	gtk_box_pack_start (GTK_BOX (content), box, TRUE, TRUE, 0);

	lbl = gtk_label_new (_("How should screen brightness be controlled?"));
	gtk_label_set_xalign (GTK_LABEL (lbl), 0.0);
	gtk_widget_set_margin_bottom (lbl, 4);
	gtk_box_pack_start (GTK_BOX (box), lbl, FALSE, FALSE, 0);

	list = gtk_list_box_new ();
	gtk_list_box_set_selection_mode (GTK_LIST_BOX (list), GTK_SELECTION_NONE);
	gtk_box_pack_start (GTK_BOX (box), list, TRUE, TRUE, 0);

	gpm_applet_add_backend_row (list, &group, "auto",
		_("Automatic"), _("Pick the best available method"), current);
	gpm_applet_add_backend_row (list, &group, "notebook",
		_("Laptop panel"), _("Backlight through /sys/class/backlight"), current);
	gpm_applet_add_backend_row (list, &group, "kernel",
		_("Monitor, kernel driver (ddcci)"),
		_("Reliable DDC/CI handled by the kernel"), current);
	gpm_applet_add_backend_row (list, &group, "ddc",
		_("Monitor, DDC/CI (libddcutil)"),
		_("Talks to the monitor directly from userspace"), current);
	gpm_applet_add_backend_row (list, &group, "gamma",
		_("Software dimming (gamma)"),
		_("Darkens the picture, not the backlight. Always available"), current);

	gtk_widget_show_all (dialog);
	/* NOT gtk_dialog_run(): it spins its own recursive main loop with a modal
	 * grab, which freezes the panel menu and breaks window dragging for the
	 * whole session while the dialog is open. */
	g_signal_connect_swapped (dialog, "response",
				  G_CALLBACK (gtk_widget_destroy), dialog);

	g_free (current);
	g_object_unref (settings);
}


#ifdef HAVE_WAYLAND
/**
 * gpm_applet_barrier_press_cb:
 *
 * A layer-shell popup has no grab: without this fullscreen transparent
 * surface a click on the desktop or the menu would go to that window and the
 * popup would stay open forever.  The barrier sits in the same layer, mapped
 * before the popup, so the compositor stacks the popup above it and the slider
 * still receives its own pointer events (no grab is involved at all).
 **/
static gboolean
gpm_applet_barrier_press_cb (GtkWidget *widget, GdkEventButton *event, GpmBrightnessApplet *applet)
{
	if (applet->popup != NULL)
		gtk_widget_hide (applet->popup);
	gtk_widget_hide (widget);
	applet->popped = FALSE;
	gpm_applet_update_tooltip (applet);
	gpm_applet_reset_button (applet);
	return TRUE;
}

/**
 * gpm_applet_create_barrier:
 *
 * Transparent fullscreen layer-shell surface that catches clicks outside the
 * popup.  Input hit-testing uses the surface, not pixel alpha, so an
 * app-paintable window with a transparent background still receives clicks.
 **/
static void
gpm_applet_create_barrier (GpmBrightnessApplet *applet)
{
	GtkCssProvider *css;

	if (applet->barrier != NULL)
		return;

	applet->barrier = gtk_window_new (GTK_WINDOW_TOPLEVEL);
	gtk_widget_set_app_paintable (applet->barrier, TRUE);
	gtk_window_set_decorated (GTK_WINDOW (applet->barrier), FALSE);
	gtk_window_set_resizable (GTK_WINDOW (applet->barrier), FALSE);
	gtk_layer_init_for_window (GTK_WINDOW (applet->barrier));
	gtk_layer_set_layer (GTK_WINDOW (applet->barrier), GTK_LAYER_SHELL_LAYER_TOP);
	gtk_layer_set_namespace (GTK_WINDOW (applet->barrier), "mate-panel-brightness-barrier");
	gtk_layer_set_anchor (GTK_WINDOW (applet->barrier), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
	gtk_layer_set_anchor (GTK_WINDOW (applet->barrier), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
	gtk_layer_set_anchor (GTK_WINDOW (applet->barrier), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
	gtk_layer_set_anchor (GTK_WINDOW (applet->barrier), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
	gtk_layer_set_keyboard_mode (GTK_WINDOW (applet->barrier), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);

	css = gtk_css_provider_new ();
	gtk_css_provider_load_from_data (css, "window { background-color: transparent; }", -1, NULL);
	gtk_style_context_add_provider (gtk_widget_get_style_context (applet->barrier),
					GTK_STYLE_PROVIDER (css),
					GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
	g_object_unref (css);

	gtk_widget_add_events (applet->barrier, GDK_BUTTON_PRESS_MASK);
	g_signal_connect (G_OBJECT (applet->barrier), "button-press-event",
			  G_CALLBACK (gpm_applet_barrier_press_cb), applet);
}
#endif

/**
 * gpm_applet_create_popup:
 * @applet: Brightness applet instance
 *
 * cretes a new popup according to orientation of panel
 **/
static void
gpm_applet_create_popup (GpmBrightnessApplet *applet)
{
	static GtkWidget *box, *frame;
	GtkWidget       *toplevel;
	GtkStyleContext *context;
	GdkScreen       *screen;
	GdkVisual       *visual;
	gint orientation = mate_panel_applet_get_orient (MATE_PANEL_APPLET (MATE_PANEL_APPLET (applet)));

	gpm_applet_destroy_popup_cb (applet);

	/* slider */
	if (MATE_PANEL_APPLET_VERTICAL(orientation)) {
		applet->slider = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
		gtk_widget_set_size_request (applet->slider, 100, -1);
	} else {
		applet->slider = gtk_scale_new_with_range (GTK_ORIENTATION_VERTICAL, 0, 100, 1);
		gtk_widget_set_size_request (applet->slider, -1, 100);
	}
	gtk_range_set_inverted (GTK_RANGE(applet->slider), TRUE);
	gtk_scale_set_draw_value (GTK_SCALE(applet->slider), FALSE);
	gtk_range_set_value (GTK_RANGE(applet->slider), applet->level);
	g_signal_connect (G_OBJECT(applet->slider), "value-changed", G_CALLBACK(gpm_applet_slide_cb), applet);
	g_signal_connect (G_OBJECT(applet->slider), "button-press-event",
			  G_CALLBACK(gpm_applet_slider_press_cb), applet);
	g_signal_connect (G_OBJECT(applet->slider), "button-release-event",
			  G_CALLBACK(gpm_applet_slider_release_cb), applet);

	/* minus button */
	applet->btn_minus = gtk_button_new_with_label ("\342\210\222"); /* U+2212 MINUS SIGN */
	gtk_button_set_relief (GTK_BUTTON(applet->btn_minus), GTK_RELIEF_NONE);
	gtk_widget_set_can_focus (applet->btn_minus, FALSE);
	g_signal_connect (G_OBJECT(applet->btn_minus), "pressed", G_CALLBACK(gpm_applet_minus_cb), applet);

	/* plus button */
	applet->btn_plus = gtk_button_new_with_label ("+");
	gtk_button_set_relief (GTK_BUTTON(applet->btn_plus), GTK_RELIEF_NONE);
	gtk_widget_set_can_focus (applet->btn_plus, FALSE);
	g_signal_connect (G_OBJECT(applet->btn_plus), "pressed", G_CALLBACK(gpm_applet_plus_cb), applet);

	/* box */
	if (MATE_PANEL_APPLET_VERTICAL(orientation)) {
		box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 1);
	} else {
		box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
	}
	gtk_box_pack_start (GTK_BOX(box), applet->btn_plus, FALSE, FALSE, 0);
	gtk_box_pack_start (GTK_BOX(box), applet->slider, TRUE, TRUE, 0);
	gtk_box_pack_start (GTK_BOX(box), applet->btn_minus, FALSE, FALSE, 0);

	/* settings button: backend selection lives behind it */
	{
		GtkWidget *btn_prefs, *img;

		btn_prefs = gtk_button_new ();
		img = gtk_image_new_from_icon_name ("preferences-system",
						    GTK_ICON_SIZE_MENU);
		gtk_button_set_image (GTK_BUTTON (btn_prefs), img);
		gtk_button_set_relief (GTK_BUTTON (btn_prefs), GTK_RELIEF_NONE);
		gtk_widget_set_can_focus (btn_prefs, FALSE);
		gtk_widget_set_tooltip_text (btn_prefs, _("Brightness settings"));
		g_signal_connect (btn_prefs, "clicked",
				  G_CALLBACK (gpm_applet_show_preferences), applet);
		gtk_box_pack_start (GTK_BOX (box), btn_prefs, FALSE, FALSE, 0);
	}

	/* frame */
	frame = gtk_frame_new (NULL);
	gtk_frame_set_shadow_type (GTK_FRAME(frame), GTK_SHADOW_OUT);
	gtk_container_add (GTK_CONTAINER(frame), box);

	/* window */
	applet->popup = gtk_window_new (GTK_WINDOW_POPUP);
	gtk_window_set_type_hint (GTK_WINDOW(applet->popup), GDK_WINDOW_TYPE_HINT_UTILITY);
	gtk_container_add (GTK_CONTAINER(applet->popup), frame);

	/* window events */
	g_signal_connect (G_OBJECT(applet->popup), "button-press-event",
	                  G_CALLBACK (on_popup_button_press), applet);

	g_signal_connect (G_OBJECT(applet->popup), "key-press-event",
	                  G_CALLBACK(gpm_applet_key_press_cb), applet);

	/* Set volume control frame, slider and toplevel window to follow panel volume control theme */
	toplevel = gtk_widget_get_toplevel (frame);
	context = gtk_widget_get_style_context (GTK_WIDGET(toplevel));
	gtk_style_context_add_class(context,"mate-panel-applet-slider");
	/*Make transparency possible in gtk3 theme3 */
	screen = gtk_widget_get_screen(GTK_WIDGET(toplevel));
	visual = gdk_screen_get_rgba_visual(screen);
	gtk_widget_set_visual(GTK_WIDGET(toplevel), visual);
}

/**
 * gpm_applet_popup_cb:
 * @applet: Brightness applet instance
 *
 * pops and unpops
 **/
static gboolean
gpm_applet_popup_cb (GpmBrightnessApplet *applet, GdkEventButton *event)
{
	GtkAllocation allocation, popup_allocation;
	gint orientation, x, y;
	GdkWindow *window;
	GdkDisplay *display;
	GdkSeat *seat;

	/* react only to left mouse button */
	if (event->button != 1) {
		return FALSE;
	}

	/* if yet popped, release focus and hide */
	if (applet->popped) {
		gtk_widget_hide (applet->popup);
		if (applet->barrier != NULL)
			gtk_widget_hide (applet->barrier);
		applet->popped = FALSE;
		gpm_applet_update_tooltip (applet);
		gtk_widget_unset_state_flags (GTK_WIDGET (applet), GTK_STATE_FLAG_PRELIGHT);
		gtk_widget_queue_draw (GTK_WIDGET (applet));
		return TRUE;
	}

	/* otherwise pop */
	applet->popped = TRUE;

	/* create a new popup (initial or if panel parameters changed) */
	if (applet->popup == NULL) {
		gpm_applet_create_popup (applet);
	}

	/* update UI for current brightness */
	gpm_applet_update_popup_level (applet);

	/*Get the applet location, we need that now in wayland and later in x11*/
	gdk_window_get_origin (gtk_widget_get_window (GTK_WIDGET(applet)), &x, &y);

#ifdef HAVE_WAYLAND


	if (1 == 1)
	{
		gboolean top, bottom, left, right;
		GtkWidget *toplevel;
		toplevel = gtk_widget_get_toplevel (GTK_WIDGET (applet));

		if (!(GTK_IS_WIDGET(toplevel)))
			g_message("invalid toplevel widget");

		if (!gtk_layer_is_layer_window (GTK_WINDOW (applet->popup)))
		{
		gtk_layer_init_for_window (GTK_WINDOW (applet->popup));
		gtk_layer_set_layer (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_LAYER_TOP);
		gtk_layer_set_keyboard_mode (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND);
		}

		top = gtk_layer_get_anchor (GTK_WINDOW (toplevel), GTK_LAYER_SHELL_EDGE_TOP);
		bottom = gtk_layer_get_anchor (GTK_WINDOW (toplevel), GTK_LAYER_SHELL_EDGE_BOTTOM);
		left = gtk_layer_get_anchor (GTK_WINDOW (toplevel), GTK_LAYER_SHELL_EDGE_LEFT);
		right = gtk_layer_get_anchor (GTK_WINDOW (toplevel), GTK_LAYER_SHELL_EDGE_RIGHT);

		/*Set anchors to the edges (will hold to panel edge) and position along the panel
		 *Unset margins and anchors from any other position so as to avoid rendering issues
		 *when orientation changes as when the panel is moved
		 */

		if (top && left && right)
		{
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, x);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, 0);
		}
		if (bottom && left && right)
		{
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, FALSE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, x);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, 0);
		}
		if (left && bottom && top && !right)
		{
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_RIGHT, FALSE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, y);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, 0);
		}
		if (right && bottom && top && !left)
		{
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, FALSE);
		gtk_layer_set_anchor (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_BOTTOM, FALSE);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_TOP, y);
		gtk_layer_set_margin (GTK_WINDOW (applet->popup), GTK_LAYER_SHELL_EDGE_LEFT, 0);
		}
	}

#endif /* HAVE_WAYLAND */

#ifdef HAVE_WAYLAND
	/* The barrier must be mapped BEFORE the popup so the compositor stacks the
	 * popup above it in the same layer; otherwise the barrier eats its clicks. */
	if (gdk_display_get_default () != NULL &&
	    GDK_IS_WAYLAND_DISPLAY (gdk_display_get_default ())) {
		gpm_applet_create_barrier (applet);
		gtk_widget_show (applet->barrier);
	}
#endif

	gtk_widget_show_all (applet->popup);

	/* retrieve geometry parameters and move window appropriately */
	orientation = mate_panel_applet_get_orient (MATE_PANEL_APPLET (MATE_PANEL_APPLET (applet)));
	gtk_widget_get_allocation (GTK_WIDGET (applet), &allocation);
	gtk_widget_get_allocation (GTK_WIDGET (applet->popup), &popup_allocation);

	switch (orientation) {
	case MATE_PANEL_APPLET_ORIENT_DOWN:
		x += allocation.x + allocation.width/2;
		y += allocation.y + allocation.height;
		x -= popup_allocation.width/2;
		break;
	case MATE_PANEL_APPLET_ORIENT_UP:
		x += allocation.x + allocation.width/2;
		y += allocation.y;
		x -= popup_allocation.width/2;
		y -= popup_allocation.height;
		break;
	case MATE_PANEL_APPLET_ORIENT_RIGHT:
		y += allocation.y + allocation.height/2;
		x += allocation.x + allocation.width;
		y -= popup_allocation.height/2;
		break;
	case MATE_PANEL_APPLET_ORIENT_LEFT:
		y += allocation.y + allocation.height/2;
		x += allocation.x;
		x -= popup_allocation.width;
		y -= popup_allocation.height/2;
		break;
	default:
		g_assert_not_reached ();
	}

	gtk_window_move (GTK_WINDOW (applet->popup), x, y);

	/* grab input */
	window = gtk_widget_get_window (GTK_WIDGET (applet->popup));
	display = gdk_window_get_display (window);
	seat = gdk_display_get_default_seat (display);
	gdk_seat_grab (seat,
	               window,
	               GDK_SEAT_CAPABILITY_ALL,
	               TRUE,
	               NULL,
	               NULL,
	               NULL,
	               NULL);

	return TRUE;
}

/**
 * gpm_applet_theme_change_cb:
 *
 * Updtes icon when theme changes
 **/
static void
gpm_applet_theme_change_cb (GtkIconTheme *icon_theme, gpointer data)
{
	GpmBrightnessApplet *applet = GPM_BRIGHTNESS_APPLET (data);
	gpm_applet_get_icon (applet);
}

/**
 * gpm_applet_stop_scroll_events_cb:
 *
 * Prevents scroll events from reaching the tooltip
 **/
static void
gpm_applet_stop_scroll_events_cb (GtkWidget *widget, GdkEvent  *event)
{
	if (event->type == GDK_SCROLL)
		g_signal_stop_emission_by_name (widget, "event-after");
}

/**
 * gpm_applet_dialog_about_cb:
 *
 * displays about dialog
 **/
static void
gpm_applet_dialog_about_cb (GtkAction *action, gpointer data)
{
	static const gchar *authors[] = {
		"Benjamin Canou <bookeldor@gmail.com>",
		"Richard Hughes <richard@hughsie.com>",
		NULL
	};

	const char *documenters [] = {
		NULL
	};

	const char *license[] = {
		 N_("Power Manager is free software; you can redistribute it and/or "
		   "modify it under the terms of the GNU General Public License "
		   "as published by the Free Software Foundation; either version 2 "
		   "of the License, or (at your option) any later version."),

		 N_("Power Manager is distributed in the hope that it will be useful, "
		   "but WITHOUT ANY WARRANTY; without even the implied warranty of "
		   "MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the "
		   "GNU General Public License for more details."),

		 N_("You should have received a copy of the GNU General Public License "
		   "along with this program; if not, write to the Free Software "
		   "Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA "
		   "02110-1301, USA.")
	};

	char *license_trans;

	license_trans = g_strjoin("\n\n", _(license[0]), _(license[1]), _(license[2]), NULL);

	GtkWidget *about = g_object_new (GTK_TYPE_ABOUT_DIALOG,
	                       "program-name", GPM_BRIGHTNESS_APPLET_NAME,
	                       "version", VERSION,
	                       "title", _("About Power Manager Brightness Applet"),
	                       "comments", GPM_BRIGHTNESS_APPLET_DESC,
	                       "copyright", _("Copyright \xC2\xA9 2006 Benjamin Canou\n"
	                                      "Copyright \xC2\xA9 2011-2021 MATE developers"),
	                       "icon-name", GPM_BRIGHTNESS_APPLET_ICON,
	                       "logo-icon-name", GPM_BRIGHTNESS_APPLET_ICON,
	                       "license", license_trans,
	                       "authors", authors,
	                       "documenters", documenters,
	                       "translator-credits", _("translator-credits"),
	                       "wrap-license", TRUE,
	                       "website", PACKAGE_URL,
	                       NULL);

	g_signal_connect_swapped (about, "response",
	                          G_CALLBACK (gtk_widget_destroy), about);
	gtk_widget_show (about);
	g_free (license_trans);
}

/**
 * gpm_applet_help_cb:
 *
 * open gpm help
 **/
static void
gpm_applet_help_cb (GtkAction *action, gpointer data)
{
	gpm_help_display ("applets-general#applets-brightness");
}

/**
 * gpm_applet_destroy_cb:
 * @widget: Class instance to destroy
 **/
static void
gpm_applet_destroy_cb (GtkWidget *widget)
{
	GpmBrightnessApplet *applet = GPM_BRIGHTNESS_APPLET(widget);

	if (applet->slider_delay_id) {
		g_source_remove (applet->slider_delay_id);
		applet->slider_delay_id = 0;
	}
	if (applet->poll_id != 0) {
		g_source_remove (applet->poll_id);
		applet->poll_id = 0;
	}

	g_bus_unwatch_name (applet->bus_watch_id);
	if (applet->icon != NULL)
		g_object_unref (applet->icon);
}

/**
 * gpm_brightness_applet_class_init:
 * @klass: Class instance
 **/
static void
gpm_brightness_applet_class_init (GpmBrightnessAppletClass *class)
{
	/* nothing to do here */
}

static void
brightness_changed_cb (DBusGProxy          *proxy,
		       guint	            brightness,
		       GpmBrightnessApplet *applet)
{
	g_debug ("BrightnessChanged detected: %u\n", brightness);

	/* Drop the daemon's late reports while it is still working through what
	 * the user asked for: with a coalescing worker the value it announces can
	 * be an intermediate one, and taking it would snap the handle back - the
	 * user drags to 40, the monitor goes to 40, and the slider jumps back to
	 * 65 because that write landed first.
	 *
	 * The window expires on TIME only, never on the first matching report.
	 * Measured: closing it at the first match let a second, older report -
	 * the previous value, announced by the write that was still being
	 * verified - arrive with no window left and pull the handle back. */
	if (applet->settle_until != 0) {
		if (g_get_monotonic_time () < applet->settle_until) {
			if (brightness != applet->level_requested) {
				g_debug ("ignoring the stale report of %u%%, asked for %u%%",
					 brightness, applet->level_requested);
				return;
			}
			/* The user's own value: nothing to update, the handle is
			 * already there. */
			return;
		}
		applet->settle_until = 0;
	}

	applet->level = brightness;

	/* Switching the backend resets the level in the daemon.  Without this the
	 * popup keeps the handle where the user left it and shows a value that is
	 * no longer applied.  Block the value-changed handler while syncing, so
	 * the update does not bounce back to the daemon as a new write. */
	if (applet->popup != NULL && applet->slider != NULL) {
		g_signal_handlers_block_by_func (applet->slider,
						 G_CALLBACK (gpm_applet_slide_cb),
						 applet);
		gpm_applet_update_popup_level (applet);
		g_signal_handlers_unblock_by_func (applet->slider,
						   G_CALLBACK (gpm_applet_slide_cb),
						   applet);
	}
}

/**
 * gpm_brightness_applet_dbus_connect:
 **/
static gboolean
gpm_brightness_applet_dbus_connect (GpmBrightnessApplet *applet)
{
	GError *error = NULL;

	if (applet->connection == NULL) {
		g_debug ("get connection\n");
		g_clear_error (&error);
		applet->connection = dbus_g_bus_get (DBUS_BUS_SESSION, &error);
		if (error != NULL) {
			g_warning ("Could not connect to DBUS daemon: %s", error->message);
			g_error_free (error);
			applet->connection = NULL;
			return FALSE;
		}
	}
	if (applet->proxy == NULL) {
		g_debug ("get proxy\n");
		g_clear_error (&error);
		applet->proxy = dbus_g_proxy_new_for_name_owner (applet->connection,
							 GPM_DBUS_SERVICE,
							 GPM_DBUS_PATH_BACKLIGHT,
							 GPM_DBUS_INTERFACE_BACKLIGHT,
							 &error);
		if (error != NULL) {
			g_warning ("Cannot connect, maybe the daemon is not running: %s\n", error->message);
			g_error_free (error);
			applet->proxy = NULL;
			return FALSE;
		}
		dbus_g_proxy_add_signal (applet->proxy, "BrightnessChanged",
					 G_TYPE_UINT, G_TYPE_INVALID);
		/* Bound every later call on this proxy.  The default is 25 s, and a
		 * single hung call blocks the panel's main loop for that long. */
		dbus_g_proxy_set_default_timeout (applet->proxy, 2000);
		dbus_g_proxy_connect_signal (applet->proxy, "BrightnessChanged",
					     G_CALLBACK (brightness_changed_cb),
					     applet, NULL);
		/* reset, we might be starting race - asynchronously, see
		 * gpm_applet_get_brightness_async() for why this must not block */
		gpm_applet_get_brightness_async (applet);
	}
	return TRUE;
}

/**
 * gpm_brightness_applet_dbus_disconnect:
 **/
static gboolean
gpm_brightness_applet_dbus_disconnect (GpmBrightnessApplet *applet)
{
	if (applet->proxy != NULL) {
		g_debug ("removing proxy\n");
		g_object_unref (applet->proxy);
		applet->proxy = NULL;
	}
	return TRUE;
}

/**
 * gpm_brightness_applet_poll_cb:
 *
 * The name watcher is event driven and should be enough, but it can miss the
 * transition when the daemon is started by D-Bus activation right after the
 * applet.  Poll every couple of seconds as a fallback, and use a real call so
 * the poll also ACTIVATES the service - see the comment inside.
 **/
static void
gpm_brightness_applet_poll_done_cb (GObject *source_object, GAsyncResult *res,
				    gpointer data)
{
	GpmBrightnessApplet *applet = data;
	GVariant *reply;
	gboolean has_owner;

	applet->poll_busy = FALSE;

	reply = g_dbus_connection_call_finish (G_DBUS_CONNECTION (source_object), res, NULL);
	has_owner = (reply != NULL);
	if (reply != NULL)
		g_variant_unref (reply);

	if (has_owner && applet->proxy == NULL) {
		gpm_brightness_applet_dbus_connect (applet);
		gpm_applet_update_tooltip (applet);
		gpm_applet_draw_cb (applet);
	} else if (!has_owner && applet->proxy != NULL) {
		gpm_brightness_applet_dbus_disconnect (applet);
		gpm_applet_update_tooltip (applet);
		gpm_applet_draw_cb (applet);
	}

	g_object_unref (applet);
}

static gboolean
gpm_brightness_applet_poll_cb (GpmBrightnessApplet *applet)
{
	GDBusConnection *bus;
	GVariant *reply;
	gboolean has_owner = FALSE;

	/* Nothing to do while the daemon is connected and has answered: the name
	 * watcher reports its disappearance and clears the proxy.  Polling with a
	 * real call every tick would otherwise cost a full ramp read in the daemon
	 * every 2 s on X11 (measured ~30 ms), for nothing.
	 *
	 * "and has answered" is the load-bearing half.  The first read is bounded
	 * to 3 s, and the daemon can spend longer than that inside its DDC open at
	 * startup (measured: ~25 s while libddcutil probes the buses).  That read
	 * fails, the proxy stays valid, and without a retry the tray keeps the
	 * "disabled" icon for the whole session - the level is only picked up again
	 * when the user happens to touch the slider.  So keep retrying, slowly,
	 * until the daemon answers once. */
	if (applet->proxy != NULL) {
		if (applet->call_worked)
			return TRUE;

		if (g_get_monotonic_time () - applet->last_activation <
		    5 * G_USEC_PER_SEC)
			return TRUE;

		applet->last_activation = g_get_monotonic_time ();
		gpm_applet_get_brightness_async (applet);
		return TRUE;
	}

	if (applet->poll_busy)
		return TRUE;

	bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
	if (bus == NULL)
		return TRUE;

	/* Cheap question first: does anybody own the name? */
	reply = g_dbus_connection_call_sync (bus,
					     "org.freedesktop.DBus",
					     "/org/freedesktop/DBus",
					     "org.freedesktop.DBus",
					     "NameHasOwner",
					     g_variant_new ("(s)", GPM_DBUS_SERVICE),
					     G_VARIANT_TYPE ("(b)"),
					     G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
	if (reply != NULL) {
		g_variant_get (reply, "(b)", &has_owner);
		g_variant_unref (reply);
	}

	if (has_owner) {
		g_object_unref (bus);
		gpm_brightness_applet_dbus_connect (applet);
		gpm_applet_update_tooltip (applet);
		gpm_applet_draw_cb (applet);
		return TRUE;
	}

	/* Nobody owns it.  Activate through a real call, but not on every tick:
	 * when the daemon cannot start at all (no DISPLAY in the bus environment,
	 * for one) this would spawn a dying process every two seconds. */
	if (g_get_monotonic_time () - applet->last_activation <
	    30 * G_USEC_PER_SEC) {
		g_object_unref (bus);
		return TRUE;
	}
	applet->last_activation = g_get_monotonic_time ();
	applet->poll_busy = TRUE;

	/* A REAL call to the service, not NameHasOwner: the session bus activates
	 * org.mate.PowerManager on the first call, and that is the only thing that
	 * starts the daemon in a session running no XDG autostart - the Wayland
	 * session has no mate-session, so nothing else ever brings it up and the
	 * applet sat there with the red "no daemon" icon.  Asynchronous on
	 * purpose: activation waits for the service to appear, and that takes
	 * seconds while libddcutil scans its buses. */
	g_dbus_connection_call (bus,
				GPM_DBUS_SERVICE,
				GPM_DBUS_PATH_BACKLIGHT,
				GPM_DBUS_INTERFACE_BACKLIGHT,
				"GetBrightness",
				NULL,
				G_VARIANT_TYPE ("(u)"),
				G_DBUS_CALL_FLAGS_NONE,
				20000,
				NULL,
				gpm_brightness_applet_poll_done_cb,
				g_object_ref (applet));
	g_object_unref (bus);

	return TRUE;
}

/**
 * gpm_brightness_applet_name_appeared_cb:
 **/
static void
gpm_brightness_applet_name_appeared_cb (GDBusConnection *connection,
					const gchar *name,
					const gchar *name_owner,
					GpmBrightnessApplet *applet)
{
	gpm_brightness_applet_dbus_connect (applet);
	gpm_applet_update_tooltip (applet);
	gpm_applet_draw_cb (applet);
}

/**
 * gpm_brightness_applet_name_vanished_cb:
 **/
static void
gpm_brightness_applet_name_vanished_cb (GDBusConnection *connection,
					 const gchar *name,
					 GpmBrightnessApplet *applet)
{
	gpm_brightness_applet_dbus_disconnect (applet);
	gpm_applet_update_tooltip (applet);
	gpm_applet_draw_cb (applet);
}

/**
 * gpm_brightness_applet_init:
 * @applet: Brightness applet instance
 **/
static void
gpm_brightness_applet_init (GpmBrightnessApplet *applet)
{
	/* initialize fields */
	applet->size = 0;
	applet->call_worked = TRUE;
	applet->popped = FALSE;
	applet->popup = NULL;
	applet->icon = NULL;
	applet->connection = NULL;
	applet->proxy = NULL;
	applet->slider_delay_id = 0;

	/* Add application specific icons to search path */
	gtk_icon_theme_append_search_path (gtk_icon_theme_get_default (),
	                                   GPM_ICONS_DATA);

	/* monitor the daemon */
	applet->bus_watch_id =
		g_bus_watch_name (G_BUS_TYPE_SESSION,
				  GPM_DBUS_SERVICE,
				  G_BUS_NAME_WATCHER_FLAGS_NONE,
				  (GBusNameAppearedCallback) gpm_brightness_applet_name_appeared_cb,
				  (GBusNameVanishedCallback) gpm_brightness_applet_name_vanished_cb,
				  applet, NULL);

	/* cheap presence fallback, see gpm_brightness_applet_poll_cb() */
	applet->poll_id = g_timeout_add_seconds (2,
						 (GSourceFunc) gpm_brightness_applet_poll_cb,
						 applet);

	/* coldplug - asynchronous: at login the daemon may still be scanning
	 * DDC buses, and a synchronous read here froze the entire panel for the
	 * length of that scan (measured: minutes, with at-spi giving up on the
	 * panel twice).  The proxy appears through the name watcher, the level
	 * through the callback. */
	gpm_applet_get_brightness_async (applet);

	/* prepare */
	mate_panel_applet_set_flags (MATE_PANEL_APPLET (applet), MATE_PANEL_APPLET_EXPAND_MINOR);
	gtk_widget_set_events (GTK_WIDGET (applet), GDK_SCROLL_MASK);

	/* show */
	gtk_widget_show_all (GTK_WIDGET(applet));

	/* set appropriate size and load icon accordingly */
	gpm_applet_draw_cb (applet);

	/* connect */
	g_signal_connect (G_OBJECT(applet), "button-press-event",
			  G_CALLBACK(gpm_applet_popup_cb), NULL);

	g_signal_connect (G_OBJECT(applet), "scroll-event",
			  G_CALLBACK(gpm_applet_scroll_cb), NULL);

	/* We use g_signal_connect_after because letting the panel draw
	 * the background is the only way to have the correct
	 * background when a theme defines a background picture. */
	g_signal_connect_after (G_OBJECT(applet), "draw",
				G_CALLBACK(gpm_applet_draw_cb), NULL);

	g_signal_connect (G_OBJECT(applet), "change-background",
			  G_CALLBACK(gpm_applet_change_background_cb), NULL);

	g_signal_connect (G_OBJECT(applet), "change-orient",
			  G_CALLBACK(gpm_applet_draw_cb), NULL);

	g_signal_connect (G_OBJECT(applet), "change-orient",
			  G_CALLBACK(gpm_applet_destroy_popup_cb), NULL);

	g_signal_connect (G_OBJECT(applet), "destroy",
			  G_CALLBACK(gpm_applet_destroy_cb), NULL);

	/* prevent scroll events from reaching the tooltip */
	g_signal_connect (G_OBJECT (applet), "event-after", G_CALLBACK (gpm_applet_stop_scroll_events_cb), NULL);

	g_signal_connect (gtk_icon_theme_get_default (), "changed", G_CALLBACK (gpm_applet_theme_change_cb), applet);
}

/**
 * gpm_applet_cb:
 * @_applet: GpmBrightnessApplet instance created by the applet factory
 * @iid: Applet id
 *
 * the function called by libmate-panel-applet factory after creation
 **/
static gboolean
gpm_applet_cb (MatePanelApplet *_applet, const gchar *iid, gpointer data)
{
	GpmBrightnessApplet *applet = GPM_BRIGHTNESS_APPLET(_applet);
	GtkActionGroup *action_group;

	static const GtkActionEntry menu_actions [] = {
		{ "Settings", "preferences-system", N_("_Settings"),
		  NULL, NULL,
		  G_CALLBACK (gpm_applet_show_preferences) },
		{ "About", "help-about", N_("_About"),
		  NULL, NULL,
		  G_CALLBACK (gpm_applet_dialog_about_cb) },
		{ "Help", "help-browser", N_("_Help"),
		  NULL, NULL,
		  G_CALLBACK (gpm_applet_help_cb) }
	};

	if (strcmp (iid, GPM_BRIGHTNESS_APPLET_ID) != 0) {
		return FALSE;
	}

	action_group = gtk_action_group_new ("Brightness Applet Actions");
	gtk_action_group_set_translation_domain (action_group, GETTEXT_PACKAGE);
	gtk_action_group_add_actions (action_group,
				      menu_actions,
				      G_N_ELEMENTS (menu_actions),
				      applet);
	mate_panel_applet_setup_menu_from_file (MATE_PANEL_APPLET (applet),
	                                        BRIGHTNESS_MENU_UI_DIR "/brightness-applet-menu.xml",
	                                        action_group);
	g_object_unref (action_group);

	gpm_applet_draw_cb (applet);
	return TRUE;
}

/**
 * this generates a main with a applet factory
 **/
#ifdef APPLETS_INPROCESS
MATE_PANEL_APPLET_IN_PROCESS_FACTORY
 (/* the factory iid */
 GPM_BRIGHTNESS_APPLET_FACTORY_ID,
 /* generates brightness applets instead of regular mate applets  */
 GPM_TYPE_BRIGHTNESS_APPLET,
 /* the applet name */
 "BrightnessApplet",
 /* our callback (with no user data) */
 gpm_applet_cb, NULL)
#else
MATE_PANEL_APPLET_OUT_PROCESS_FACTORY
 (/* the factory iid */
 GPM_BRIGHTNESS_APPLET_FACTORY_ID,
 /* generates brightness applets instead of regular mate applets  */
 GPM_TYPE_BRIGHTNESS_APPLET,
 /* the applet name */
 "BrightnessApplet",
 /* our callback (with no user data) */
 gpm_applet_cb, NULL)
#endif
