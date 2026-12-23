/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 *
 * Copyright (C) 2008-2010 Richard Hughes <richard@hughsie.com>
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

#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <errno.h>

#ifdef HAVE_X11
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <gdk/gdkx.h>
#endif /* HAVE_X11 */

#ifdef HAVE_WAYLAND
#include <gdk/gdkwayland.h>
#endif /* HAVE_WAYLAND */

#include <gtk/gtk.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif /* HAVE_UNISTD_H */

#include "egg-discrete.h"

#ifdef HAVE_DDCUTIL
#include <ddcutil_status_codes.h>
#include <ddcutil_c_api.h>

/* VCP 0x10 is "Brightness"; the nVidia driver fails the read-back of a write
 * that actually landed, hence the "2" variant below and the retries. */
#define GPM_DDC_BRIGHTNESS_CODE	0x10
#define GPM_DDC_RETRIES		3
#define GPM_DDC_OPEN_RETRIES	2
/* how long to wait before writing the brightness again after the monitor
 * stopped answering (it may be showing another input or be asleep) */
#define GPM_DDC_RETRY_SECONDS	3
/* A monitor that was switched to another input ignores writes without telling
 * us (with verification off rc=0 only means the bytes went out), and some
 * panels reset their own brightness.  Re-read the value now and then and write
 * it again when it is not what the user asked for. */
#define GPM_DDC_REASSERT_SECONDS	15
/* How soon to verify a write.  DDCRC_OK from the driver only means the bytes
 * were handed to it, so every write is read back - and after a delay, because
 * this driver keeps reporting the previous value for up to a second. */
#define GPM_DDC_FIRST_WRITE_CHECK	2
#define GPM_DDC_APPLY_MS	200
#define GPM_DDC_CONFIRM_TRIES	2
#define GPM_DDC_SETTLE_MS	250
/* Bus that carries the monitor, used when detection comes back empty. */
#define GPM_DDC_BUSNO		3
/* Measured on the SMBX2235: eight reads with no pause succeed 5/8, with a
 * 0.5 s pause 7/8.  Keep roughly that much space between bus operations. */
/* Dragging the slider sends a value every few tens of milliseconds and the
 * worker coalesces them, so brightness moves in steps rather than continuously.
 * Measured: shortening this to 120 ms does not help - writes then collide with
 * each other and come back DDCRC_RETRIES, three attempts for a single value and
 * over two seconds of delay.  450 ms is the point where every write lands on
 * the first try, which is the faster experience despite the bigger step. */
#define GPM_DDC_MIN_INTERVAL_MS	450
#endif

#include "gpm-brightness.h"

#ifdef HAVE_WAYLAND
#include "gpm-gamma-wayland.h"
#endif
#include "gpm-common.h"
#include "gpm-marshal.h"

#define GPM_SOLE_SETTER_USE_CACHE	TRUE	/* this may be insanity */

/* A gamma ramp of 0 makes the screen unreadable - there is no hardware
 * backlight to restore it with a button, so keep a floor. */
#define GPM_GAMMA_MIN_LEVEL		0.10
/* same for the gamma ramp: a Wayland output can vanish (monitor switched to
 * another input) and come back; keep pushing the last value until it sticks */
#define GPM_GAMMA_RETRY_SECONDS	5

struct GpmBrightnessPrivate
{
	gboolean		 has_changed_events;
	gboolean		 cache_trusted;
	guint			 cache_percentage;
	guint			 last_set_hw;
	gboolean		 has_extension;
	gboolean		 use_gamma;	/* no "Backlight" output property: drive CRTC gamma */
	gdouble			 gamma_level;	/* 0.0 .. 1.0, 1.0 = untouched */
	GSettings		*settings;
	gchar			*backend;	/* auto | notebook | kernel | ddc | gamma */
	/* Set only when libddcutil is available, but kept outside the #ifdef: the
	 * backend selection and the set() path consult it either way. */
	gboolean		 use_ddc;	/* real monitor brightness through DDC/CI */
	/* Outside the #ifdef like use_ddc: the property and the applet's
	 * MonitorReachable read it with or without libddcutil. */
	gboolean		 ddc_reachable;   /* what D-Bus tells the applet */
#ifdef HAVE_DDCUTIL
	DDCA_Display_Handle	 ddc_handle;
	guint			 ddc_max;	/* VCP 0x10 maximum, read once */
	GThread			*ddc_thread;	/* owns the bus; never blocks the UI */
	guint			 ddc_start_idle;/* pending worker spawn, 0 = none */
	gboolean		 ddc_locks_ready;
	guint			 ddc_fail_streak; /* consecutive bus failures, see reopen */
	guint			 ddc_mismatch_streak; /* writes that did not reach the panel */
	guint			 ddc_read_fail_streak; /* unreadable rounds, see the loop */
	guint			 ddc_unreadable;  /* consecutive rounds with no value */
	gint64			 ddc_last_write_us; /* monotonic, to spot a long idle */
	GMutex			 ddc_lock;
	GCond			 ddc_cond;
	gboolean		 ddc_stop;
	gboolean		 ddc_has_work;
	guint			 ddc_target;	/* percentage waiting to be written */
	guint			 ddc_reassert;	/* current re-assert interval, grows on repeats */
	gint64			 ddc_last_op;	/* monotonic time of the last bus operation */
#endif
	gboolean		 hw_changed;
	gint			 extension_levels;
	gint			 rr_event_base;	/* RandR event base, 0 until init wired it */
	guint			 retry_id;	/* pending re-apply after the output came back */
	guint			 retry_percentage;
	gint			 extension_current;
#ifdef HAVE_X11
	Atom			 backlight;
	Display			*dpy;
	GdkWindow		*root_window;
	guint			 shared_value;
	/* A cache of XRRScreenResources is used as XRRGetScreenResources is expensive */
	GPtrArray		*resources;
#endif
};

enum {
	BRIGHTNESS_CHANGED,
	LAST_SIGNAL
};

enum {
	PROP_0,
	PROP_MONITOR_REACHABLE
};

#ifdef HAVE_X11
typedef enum {
	ACTION_BACKLIGHT_GET,
	ACTION_BACKLIGHT_SET,
	ACTION_BACKLIGHT_INC,
	ACTION_BACKLIGHT_DEC
} GpmXRandROp;
#endif

G_DEFINE_TYPE_WITH_PRIVATE (GpmBrightness, gpm_brightness, G_TYPE_OBJECT)

static guint signals [LAST_SIGNAL] = { 0 };
static gpointer gpm_brightness_object = NULL;

/**
 * gpm_brightness_helper_strtoint:
 * @text: The text to be converted
 * @value: The return numeric return value
 *
 * Convert a string to a signed integer value in a safe way.
 *
 * Return value: %TRUE if the string was converted correctly
 **/
static gboolean
gpm_brightness_helper_strtoint (const gchar *text, gint *value)
{
	gchar *endptr = NULL;
	gint64 value_raw;

	if (text == NULL)
		return FALSE;

	value_raw = g_ascii_strtoll (text, &endptr, 10);

	if (endptr == text)
		return FALSE;
	if (errno == ERANGE || value_raw > G_MAXINT || value_raw < G_MININT)
		return FALSE;

	*value = (gint) value_raw;
	return TRUE;
}

/**
 * gpm_brightness_helper_get_value:
 **/
static gint
gpm_brightness_helper_get_value (const gchar *argument)
{
	gboolean ret;
	GError *error = NULL;
	gchar *stdout_data = NULL;
	gint exit_status = 0;
	gint value = -1;
	gchar *command = NULL;

	/* get the data */
	command = g_strdup_printf (LIBEXECDIR "/mate-power-backlight-helper --%s", argument);
	ret = g_spawn_command_line_sync (command,
					 &stdout_data, NULL, &exit_status, &error);
	if (!ret) {
		g_warning ("failed to get value: %s", error->message);
		g_error_free (error);
		goto out;
	}
	g_debug ("executing %s retval: %i", command, exit_status);

	/* parse for a number */
	ret = gpm_brightness_helper_strtoint (stdout_data, &value);
	if (!ret)
		goto out;
out:
	g_free (command);
	g_free (stdout_data);
	return value;
}

/**
 * gpm_brightness_helper_set_value:
 **/
static gboolean
gpm_brightness_helper_set_value (const gchar *argument, gint value)
{
	gboolean ret;
	GError *error = NULL;
	gint exit_status = 0;
	gchar *command = NULL;

	/* get the data */
	command = g_strdup_printf ("pkexec " LIBEXECDIR "/mate-power-backlight-helper --%s %i", argument, value);
	ret = g_spawn_command_line_sync (command, NULL, NULL, &exit_status, &error);
	if (!ret) {
		g_warning ("failed to set value: %s", error->message);
		g_error_free (error);
		goto out;
	}
	g_debug ("executing %s retval: %i", command, exit_status);
out:
	g_free (command);
	return ret;
}

/**
 * gpm_brightness_get_step:
 * @levels: The number of levels supported
 * Return value: the amount of hardware steps to do on each increment or decrement
 **/
static guint
gpm_brightness_get_step (guint levels)
{
	/* macbook pro has a bazzillion brightness levels, do in 5% steps */
	if (levels > 20)
		return levels / 20;
	return 1;
}

#ifdef HAVE_X11

/**
 * gpm_brightness_output_get_internal:
 **/
static gboolean
gpm_brightness_output_get_internal (GpmBrightness *brightness, RROutput output, guint *cur)
{
	unsigned long nitems;
	unsigned long bytes_after;
	guint *prop;
	Atom actual_type;
	int actual_format;
	gboolean ret = FALSE;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	if (brightness->priv->backlight == None)
		return FALSE;

	if (XRRGetOutputProperty (brightness->priv->dpy, output, brightness->priv->backlight,
				  0, 4, False, False, None,
				  &actual_type, &actual_format,
				  &nitems, &bytes_after, ((unsigned char **)&prop)) != Success) {
		g_debug ("failed to get property");
		return FALSE;
	}
	if (actual_type == XA_INTEGER && nitems == 1 && actual_format == 32) {
		memcpy (cur, prop, sizeof (guint));
		ret = TRUE;
	}
	XFree (prop);
	return ret;
}

/**
 * gpm_brightness_output_set_internal:
 **/
static gboolean
gpm_brightness_output_set_internal (GpmBrightness *brightness, RROutput output, guint value)
{
	GdkDisplay *display;

	gboolean ret = TRUE;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* don't abort on error */
	display = gdk_display_get_default ();
	gdk_x11_display_error_trap_push (display);
	XRRChangeOutputProperty (brightness->priv->dpy, output, brightness->priv->backlight, XA_INTEGER, 32,
				 PropModeReplace, (unsigned char *) &value, 1);
	XFlush (brightness->priv->dpy);
	gdk_display_flush (display);
	if (gdk_x11_display_error_trap_pop (display)) {
		g_warning ("failed to XRRChangeOutputProperty for brightness %u", value);
		ret = FALSE;
	}
	/* we changed the hardware */
	if (ret)
		brightness->priv->hw_changed = TRUE;
	return ret;
}

#ifdef HAVE_DDCUTIL
static gboolean gpm_brightness_ddc_open (GpmBrightness *brightness);
static void     gpm_brightness_ddc_info_list_drop (void);
static gboolean gpm_brightness_ddc_kick (GpmBrightness *brightness);
static gboolean gpm_brightness_ddc_set (GpmBrightness *brightness, guint percentage);
static gpointer gpm_brightness_ddc_worker (gpointer data);
static gboolean gpm_brightness_ddc_failed_cb (gpointer data);
static gboolean gpm_brightness_ddc_ready_cb (gpointer data);
static gpointer gpm_brightness_ddc_worker (gpointer data);
static gboolean gpm_brightness_start_ddc (GpmBrightness *brightness);
#endif
#ifdef HAVE_X11
static gboolean gpm_brightness_gamma_apply (GpmBrightness *brightness, gdouble level);
static void gpm_brightness_schedule_retry (GpmBrightness *brightness, guint percentage);
#endif

#ifdef HAVE_DDCUTIL
/* Stop the DDC/CI worker and release the primitives it uses.  Called before a
 * backend switch and from finalize(): starting a second worker on top of a live
 * one re-initialises a mutex that is in use and leaks the old thread, which
 * still owns the display handle. */
static void
gpm_brightness_ddc_stop (GpmBrightness *brightness)
{
	/* A spawn can still be queued: cancel it first, or it would start a worker
	 * behind the back of whoever stopped us.  Two workers means two holders of
	 * the i2c bus - the second fails flock(), the first one nobody tracks - and
	 * DDC/CI stays dead until the daemon restarts.  Measured: switching the
	 * backend quickly in the applet did exactly that. */
	if (brightness->priv->ddc_start_idle != 0)
		{
			g_source_remove (brightness->priv->ddc_start_idle);
			brightness->priv->ddc_start_idle = 0;
		}

	if (brightness->priv->ddc_thread == NULL)
		{
			/* Locks may still be initialised from a start that never got as
			 * far as spawning; hand them back so the next start is clean. */
			if (brightness->priv->ddc_locks_ready)
				{
					g_mutex_clear (&brightness->priv->ddc_lock);
					g_cond_clear (&brightness->priv->ddc_cond);
					brightness->priv->ddc_locks_ready = FALSE;
				}
			return;
		}

	g_mutex_lock (&brightness->priv->ddc_lock);
	brightness->priv->ddc_stop = TRUE;
	g_cond_signal (&brightness->priv->ddc_cond);
	g_mutex_unlock (&brightness->priv->ddc_lock);

	g_thread_join (brightness->priv->ddc_thread);
	brightness->priv->ddc_thread = NULL;

	g_mutex_clear (&brightness->priv->ddc_lock);
	g_cond_clear (&brightness->priv->ddc_cond);
	brightness->priv->ddc_locks_ready = FALSE;

	/* the worker closed the handle on its way out */
	brightness->priv->ddc_handle = NULL;
	brightness->priv->ddc_stop = FALSE;
	brightness->priv->ddc_has_work = FALSE;
}

/* Start the DDC/CI worker.  Used both when RandR reports no backlight property
 * at all and when the user forced the DDC backend. */
/* Idle that spawns the DDC worker once the main loop is running - see the
 * comment in gpm_brightness_start_ddc() for why this cannot be done inline. */
static gboolean
ddc_start_worker_idle_cb (gpointer data)
{
	GpmBrightness *brightness = GPM_BRIGHTNESS (data);

	brightness->priv->ddc_start_idle = 0;

	/* One worker only.  A second one would open the same i2c bus, lose the
	 * flock() and leave the first untracked - DDC/CI then stays dead until the
	 * daemon restarts. */
	if (brightness->priv->ddc_thread == NULL)
		brightness->priv->ddc_thread =
			g_thread_new ("ddc-brightness",
				      gpm_brightness_ddc_worker, brightness);

	g_object_unref (brightness);
	return G_SOURCE_REMOVE;
}

static gboolean
gpm_brightness_start_ddc (GpmBrightness *brightness)
{
	g_debug ("No backlight property; using DDC/CI");

	/* A worker from a previous backend may still be alive. */
	gpm_brightness_ddc_stop (brightness);

	brightness->priv->use_ddc = TRUE;
	/* Fast first check: the value has to be read before anything is written,
	 * and the retry interval only grows once the monitor is known to work. */
	brightness->priv->ddc_reassert = GPM_DDC_FIRST_WRITE_CHECK;
	/* Nothing is known about the monitor until a read answers, but the applet
	 * must not open on "unavailable" while the first round is still running. */
	brightness->priv->ddc_reachable = TRUE;
	/* A previous run may have left the screen dimmed through the gamma ramp;
	 * DDC/CI drives the backlight, so hand the picture back at full range.
	 * This matters on Wayland too: the wlr-gamma-control LUT survives until
	 * it is explicitly reset, and leaving it applied would stack software
	 * dimming on top of the hardware backlight. */
	if (gdk_display_get_default () != NULL)
		gpm_brightness_gamma_apply (brightness, 1.0);
	brightness->priv->use_gamma = FALSE;

	if (!brightness->priv->ddc_locks_ready)
		{
			g_mutex_init (&brightness->priv->ddc_lock);
			g_cond_init (&brightness->priv->ddc_cond);
			brightness->priv->ddc_locks_ready = TRUE;
		}

	/* Start the worker from an idle, not here.
	 *
	 * libddcutil spawns its own "sleep_watch_thr" as soon as ddca_init() runs,
	 * and that thread takes the shared libdbus connection to watch logind's
	 * PrepareForSleep.  mate-power-manager requests org.freedesktop.Policy.Power
	 * on the same bus right after creating the manager - a blocking
	 * send_with_reply_and_block - and the two calls collide inside libdbus:
	 * measured with gdb, the main thread sat in dbus_bus_request_name while
	 * sleep_watch_thr sat in the same library for 25 s at a time, and for that
	 * whole window the daemon answered no D-Bus method at all.
	 *
	 * An idle runs only once the main loop is up, i.e. after startup has
	 * finished, so the collision cannot happen. */
	brightness->priv->ddc_start_idle =
		g_idle_add (ddc_start_worker_idle_cb, g_object_ref (brightness));
	return TRUE;
}
#endif

/* TRUE when the session is Wayland even if this process talks X11 (Xwayland).
 * XDG_SESSION_TYPE is what the session sets; WAYLAND_DISPLAY is inherited by
 * Xwayland clients, so either one identifies it. */
static gboolean
gpm_brightness_wayland_session (void)
{
	const gchar *type = g_getenv ("XDG_SESSION_TYPE");

	return g_strcmp0 (type, "wayland") == 0 ||
	       g_getenv ("WAYLAND_DISPLAY") != NULL;
}

/**
 * gpm_brightness_setup_display:
 **/
static gboolean
gpm_brightness_setup_display (GpmBrightness *brightness)
{
	gint major, minor;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* DDC/CI and the kernel backlight do not need X at all.  On a Wayland
	 * session there is no X display to query, and the RandR probes below
	 * returned FALSE there, leaving the daemon with "Dim capable hardware not
	 * present" and the applet showing a red cross. */
	if (g_strcmp0 (brightness->priv->backend, "ddc") == 0) {
#ifdef HAVE_DDCUTIL
		g_debug ("Backend forced: ddc (no X needed)");
		return gpm_brightness_start_ddc (brightness);
#else
		return FALSE;
#endif
	}
	if (g_strcmp0 (brightness->priv->backend, "kernel") == 0) {
		gint levels = gpm_brightness_helper_get_value ("get-max-brightness");

		if (levels > 0) {
			g_debug ("Backend forced: kernel (%d levels), no X needed", levels);
			brightness->priv->extension_levels = levels;
			return TRUE;
		}
		g_debug ("Backend forced: kernel, but there is no backlight device");
		return FALSE;
	}

	/* gamma used to be X11-only.  wlroots compositors (wayfire, sway) export
	 * zwlr_gamma_control_manager_v1, so the same LUT can be pushed on Wayland;
	 * only fall back to DDC/CI when the compositor does not offer it. */
	if (g_strcmp0 (brightness->priv->backend, "gamma") == 0 &&
	    gpm_brightness_wayland_session ()) {
#ifdef HAVE_WAYLAND
		if (gpm_gamma_wayland_available ()) {
			g_debug ("Backend forced: gamma (Wayland wlr-gamma-control)");
			brightness->priv->use_gamma = TRUE;
			return TRUE;
		}
#endif
		g_debug ("gamma needs X11 or wlr-gamma-control; using DDC/CI");
#ifdef HAVE_DDCUTIL
		return gpm_brightness_start_ddc (brightness);
#else
		return FALSE;
#endif
	}

	/* Everything below talks RandR, which does not exist off X11.  Do not even
	 * ask for the X display there: GDK_DISPLAY_XDISPLAY on a Wayland display is
	 * meaningless and the probes then fail with a fatal g_error. */
	if (gdk_display_get_default () == NULL ||
	    !GDK_IS_X11_DISPLAY (gdk_display_get_default ())) {
		g_debug ("Not an X11 display: only the ddc and kernel backends are "
			 "available");
		return FALSE;
	}

	/* get the display */
	brightness->priv->dpy = GDK_DISPLAY_XDISPLAY (gdk_display_get_default());
	if (!brightness->priv->dpy) {
		g_error ("Cannot open display");
		return FALSE;
	}
	/* is XRandR new enough? */
	if (!XRRQueryVersion (brightness->priv->dpy, &major, &minor)) {
		g_debug ("RandR extension missing");
		return FALSE;
	}
	if (major < 1 || (major == 1 && minor < 3)) {
		g_debug ("RandR version %d.%d too old", major, minor);
		return FALSE;
	}
	/* Can we support "Backlight" */
	brightness->priv->backlight = XInternAtom (brightness->priv->dpy, "Backlight", True);
	if (brightness->priv->backlight == None) {
		/* Do we support "BACKLIGHT" (legacy) */
		brightness->priv->backlight = XInternAtom (brightness->priv->dpy, "BACKLIGHT", True);
		if (brightness->priv->backlight == None) {
			if (g_strcmp0 (brightness->priv->backend, "notebook") == 0) {
				g_debug ("Backend forced: notebook, but there is no "
					 "backlight property");
				return FALSE;
			}
			if (g_strcmp0 (brightness->priv->backend, "ddc") == 0) {
#ifdef HAVE_DDCUTIL
				/* A desktop monitor has no RandR backlight property,
				 * but the requested backend does not need one. */
				g_debug ("Backend forced: ddc");
				return gpm_brightness_start_ddc (brightness);
#else
				return FALSE;
#endif
			}
			if (g_strcmp0 (brightness->priv->backend, "kernel") == 0) {
				gint levels =
					gpm_brightness_helper_get_value ("get-max-brightness");

				if (levels > 0) {
					g_debug ("Backend forced: kernel (%d levels)",
						 levels);
					brightness->priv->extension_levels = levels;
					return TRUE;
				}
				g_debug ("Backend forced: kernel, but there is no "
					 "backlight device");
				return FALSE;
			}
			if (g_strcmp0 (brightness->priv->backend, "gamma") != 0 &&
			    g_strcmp0 (brightness->priv->backend, "auto") != 0) {
				/* a specific real backend was requested; do not
				 * silently fall back to gamma */
				return FALSE;
			}
			/* Desktop monitors have no backlight property at all: the only
			 * thing we can drive is the CRTC gamma ramp, which is what
			 * "xrandr --brightness" does.  Keep the backend alive for that
			 * instead of reporting "no hardware". */
			g_debug ("No outputs have backlight property; using CRTC gamma");
			brightness->priv->use_gamma = TRUE;
			brightness->priv->gamma_level = 1.0;
			return TRUE;
		}
	}

	/* The atom can exist in the server without any output carrying it - a
	 * desktop monitor has no backlight property at all - so ask the outputs. */
	{
		XRRScreenResources *resources;
		gboolean any_output = FALSE;

		gdk_x11_display_error_trap_push (gdk_display_get_default ());
		resources = XRRGetScreenResourcesCurrent (brightness->priv->dpy,
							  DefaultRootWindow (brightness->priv->dpy));
		if (resources != NULL) {
			gint i;

			for (i = 0; i < resources->noutput; i++) {
				XRRPropertyInfo *info;

				info = XRRQueryOutputProperty (brightness->priv->dpy,
							       resources->outputs[i],
							       brightness->priv->backlight);
				if (info != NULL) {
					any_output = TRUE;
					XFree (info);
					break;
				}
			}
			XRRFreeScreenResources (resources);
		}
		gdk_x11_display_error_trap_pop_ignored (gdk_display_get_default ());

		if (!any_output) {
			gboolean force_kernel =
				g_strcmp0 (brightness->priv->backend, "kernel") == 0;
#ifdef HAVE_DDCUTIL
			gboolean force_ddc =
				g_strcmp0 (brightness->priv->backend, "ddc") == 0;
#endif
			gboolean force_gamma =
				g_strcmp0 (brightness->priv->backend, "gamma") == 0;

			if (force_gamma) {
				g_debug ("Backend forced: gamma");
				brightness->priv->use_gamma = TRUE;
				brightness->priv->gamma_level = 1.0;
				return TRUE;
			}
#ifdef HAVE_DDCUTIL
			if (!force_ddc) {
				/* A backlight class device (e.g. the ddcci kernel module)
				 * is the better path: the kernel does the DDC/CI talking
				 * with its own retries, and the helper reads it. */
				gint levels = gpm_brightness_helper_get_value ("get-max-brightness");

				if (levels > 0) {
					g_debug ("Using the kernel backlight device (%d levels)",
						 levels);
					brightness->priv->extension_levels = levels;
					return TRUE;
				}
				if (force_kernel) {
					g_debug ("Backend forced: kernel, but there is no "
						 "backlight device");
					return FALSE;
				}
			}

			/* Desktop monitor: DDC/CI is the only way to touch the real
			 * backlight.  The gamma ramp below stays as the fallback. */
			return gpm_brightness_start_ddc (brightness);
#endif
			g_debug ("No output carries a backlight property; using CRTC gamma");
			brightness->priv->use_gamma = TRUE;
			brightness->priv->gamma_level = 1.0;
			return TRUE;
		}
	}

	return TRUE;
}

#ifdef HAVE_DDCUTIL
/* A handle opened before the monitor was power-cycled keeps answering OK while
 * its writes go nowhere; reopening is the only way out. */
static gboolean
gpm_brightness_ddc_reopen (GpmBrightness *brightness)
{
	if (brightness->priv->ddc_handle != NULL) {
		ddca_close_display (brightness->priv->ddc_handle);
		brightness->priv->ddc_handle = NULL;
	}

	/* Drop our cached list first: ddca_redetect_displays() releases every
	 * display ref, and our list holds refs - freeing it afterwards would
	 * touch released memory. */
	gpm_brightness_ddc_info_list_drop ();

	/* The handle is not the only thing that goes stale: libddcutil keeps its
	 * own detected-display cache, and that cache is what will not recover.
	 * Measured after a monitor power cycle:
	 *
	 *     DDC display list: rc=0 (OK), 0 display(s)
	 *
	 * repeated every three seconds for as long as the monitor was away -
	 * rc OK and an empty list, because the library answered from its cache
	 * instead of scanning the bus again.  Dropping only our list is not
	 * enough; the library has to forget its own.
	 *
	 * ddca_redetect_displays() closes every open display and invalidates
	 * all existing refs and handles, which is why the handle is closed and
	 * the list dropped before it, and why this runs on the reopen path
	 * only. */
	{
		DDCA_Status rrc = ddca_redetect_displays ();

		g_debug ("DDC/CI: redetect rc=%d (%s)", rrc, ddca_rc_name (rrc));
	}

	return gpm_brightness_ddc_open (brightness);
}

/* Count consecutive failures on the bus and reopen the handle once they stop
 * looking like noise.
 *
 * This is what makes the monitor's own power saving survivable.  When the panel
 * turns the screen off (or the user does), every later read returns EIO while
 * the handle stays "open": libddcutil keeps a file descriptor that the kernel
 * still considers valid, so it never re-probes the display by itself.  Without
 * a reopen, DDC/CI is dead for the rest of the session and only a daemon restart
 * brings it back - which is exactly how "ddc stopped working after a while,
 * gamma still fine" was reported.
 *
/* Three failures in a row, not one: this monitor also answers a single random
 * read with EIO (measured 8/10 success on a bus that is fine, and 4/12 in a bad
 * burst).  Eight, not three: a read failure does not mean the handle is bad -
 * measured, reopening the display does not make the reads succeed again - so
 * the only thing a low threshold buys is a bus close/open every few seconds.
 * Eight rounds is still under twenty seconds of a monitor that is really gone. */
#define GPM_DDC_REOPEN_AFTER 8

/* Telling "the monitor is switched off" from "the bus just dropped this
 * read" cannot be done with one transaction: this monitor fails 8 reads out of
 * 12 in a bad spell while working.  There is also no event to wait for - the
 * panel is turned off at its own front panel, so DRM status stays "connected"
 * and no DPMS transition reaches us.  So the state is inferred from the run of
 * unreadable rounds, with a fast window first (a monitor that is merely asleep
 * must come back quickly) and a slow one afterwards (a monitor that is really
 * gone must not be hit ~2100 times an hour).
 *
 * Suspect is announced after two unreadable rounds - roughly five seconds -
 * but nothing is changed yet, because two failures are common on a healthy
 * bus.  Unreachable is announced after ten rounds, about twenty seconds at the
 * fast interval.  Coming back takes two consecutive answers: one lucky read
 * after a burst is not proof that the panel is awake. */
/* Saturating ceiling for the unreadable-round counter: it must never wrap,
 * because every threshold below is compared against it. */
#define GPM_DDC_COUNTER_MAX		1000000

#define GPM_DDC_SUSPECT_ROUNDS		2
#define GPM_DDC_UNREACHABLE_ROUNDS	10

static void
gpm_brightness_ddc_note_failure (GpmBrightness *brightness)
{
	/* Only counts.  Recovery lives in gpm_brightness_ddc_get(): it reopens
	 * and kicks on the first failed round, which is the only place that can
	 * do it without holding ddc_lock (the reads unlock before touching the
	 * bus).  Reopening from here as well meant doing a bus scan with the
	 * lock held, blocking every D-Bus call the panel makes. */
	if (brightness->priv->ddc_fail_streak < GPM_DDC_REOPEN_AFTER)
		brightness->priv->ddc_fail_streak++;

	if (brightness->priv->ddc_fail_streak == GPM_DDC_REOPEN_AFTER)
		g_debug ("DDC/CI: %d failed reads in a row",
			 GPM_DDC_REOPEN_AFTER);
}

static void
gpm_brightness_ddc_note_success (GpmBrightness *brightness)
{
	brightness->priv->ddc_fail_streak = 0;
}

/* Runs on the main loop: the worker thread must never touch the GObject's
 * property from underneath the D-Bus dispatch. */
static gboolean
gpm_brightness_ddc_reachability_cb (gpointer data)
{
	GpmBrightness *brightness = GPM_BRIGHTNESS (data);

	g_object_notify (G_OBJECT (brightness), "monitor-reachable");
	g_object_unref (brightness);
	return G_SOURCE_REMOVE;
}

/* Called from the worker with ddc_lock held.  Only flips the advertised state;
 * the handle itself is left alone, because reaching this point means the read
 * answered, and a handle that answers is not the stale one. */
static void
gpm_brightness_ddc_set_reachable (GpmBrightness *brightness,
				  gboolean       reachable,
				  const gchar   *why)
{
	if (brightness->priv->ddc_reachable == reachable)
		return;

	brightness->priv->ddc_reachable = reachable;

	if (reachable)
		g_debug ("DDC/CI: the monitor answers again (%s)", why);
	else
		g_debug ("DDC/CI: the monitor stopped answering (%s)", why);

	g_idle_add (gpm_brightness_ddc_reachability_cb,
		    g_object_ref (brightness));
}

/* One round that could not read the value.  Returns the interval to wait
 * before the next one: fast while the monitor may just be asleep, slow once it
 * is known to be gone. */
static guint
gpm_brightness_ddc_note_unreadable (GpmBrightness *brightness)
{
	guint rounds;

	/* Saturate: this counter ran untouched for nineteen hours once and the
	 * wrap made every comparison against it meaningless. */
	if (brightness->priv->ddc_unreadable < GPM_DDC_COUNTER_MAX)
		brightness->priv->ddc_unreadable++;
	rounds = brightness->priv->ddc_unreadable;

	if (rounds == GPM_DDC_SUSPECT_ROUNDS)
		g_debug ("DDC/CI: %u unreadable rounds, watching the monitor",
			 rounds);

	if (rounds >= GPM_DDC_UNREACHABLE_ROUNDS) {
		gpm_brightness_ddc_set_reachable (brightness, FALSE,
						  "no readable value");
		return GPM_DDC_REASSERT_SECONDS;
	}

	return GPM_DDC_FIRST_WRITE_CHECK;
}

/* One round that did read the value.  A single success is proof enough: a
 * panel that is switched off cannot answer at all, so there is nothing to
 * confirm.  Requiring two answers in a row was wrong for this monitor - it
 * fails 4 reads out of 6 in a bad spell, so two consecutive successes almost
 * never happen and the applet would sit on "unavailable" while the panel is
 * plainly working. */
static void
gpm_brightness_ddc_note_readable (GpmBrightness *brightness)
{
	brightness->priv->ddc_unreadable = 0;

	gpm_brightness_ddc_set_reachable (brightness, TRUE, "value read back");
}

/* Called with ddc_lock held, after a round failed.  While the monitor is
 * unreachable the handle and its display list are the likeliest things to be
 * wrong, so reopen them every few rounds instead of waiting for the generic
 * failure counter - which at the slow interval meant up to two minutes of a
 * monitor that is already switched back on.
 *
 * Measured with a standalone probe: after the monitor is switched off and on
 * again, a fresh open plus a write of the value the panel already shows revives
 * the channel every time (3 of 3 EIO reads turned into OK), and once a read has
 * succeeded the channel stays up (17 of 20 rounds read on the first try).  So a
 * failed read is treated as "kick it", not as "wait and hope".
 *
 * The decision does not use the round counter any more: that counter overflowed
 * after nineteen hours of uptime, and `rounds % 2 == 0` then fired at random
 * intervals - the daemon could sit without a handle for minutes with the bus
 * perfectly healthy. */
static void
gpm_brightness_ddc_retry_open (GpmBrightness *brightness)
{
	/* No `ddc_reachable` guard here on purpose.  That flag only flips after
	 * ten rounds in a row without a readable value, and `note_readable`
	 * clears the run counter - so on a channel that fails a read and then
	 * accepts a write, the daemon can go on failing reads indefinitely while
	 * the flag still says "reachable" and the reopen never happens.
	 * Measured: eleven EIO reads in the log with not one reopen attempt.
	 *
	 * A reopen costs a bus scan and rewrites nothing, and the only caller is
	 * the failed-read path, so it is always appropriate there. */

	/* Reopening scans the buses: never hold the lock the D-Bus calls want. */
	g_mutex_unlock (&brightness->priv->ddc_lock);
	if (gpm_brightness_ddc_reopen (brightness)) {
		g_debug ("DDC/CI: reopened the display while the monitor was away");
		/* The reopen alone is not enough: the channel stays stuck until a
		 * full write transaction goes out.  Send the value the panel
		 * already has, so the screen does not change. */
		if (brightness->priv->cache_trusted)
			gpm_brightness_ddc_kick (brightness);
	}
	g_mutex_lock (&brightness->priv->ddc_lock);
}

/* Send the value the panel already shows, as a full write transaction.
 *
 * Measured with a standalone probe: after the monitor has been switched off and
 * on again, reads fail with EIO while writes still report DDCRC_OK - and a write
 * clears that state every time (3 of 3), after which reads succeed (17 of 20
 * rounds read on the first try).  This is the "restart" the channel needs, and it
 * costs nothing on screen because the value is the one already applied. */
static gboolean
gpm_brightness_ddc_kick (GpmBrightness *brightness)
{
	DDCA_Status rc;
	guint       target;
	guint       max = brightness->priv->ddc_max;

	if (brightness->priv->ddc_handle == NULL || max == 0)
		return FALSE;

	target = (brightness->priv->cache_percentage * max + 50) / 100;
	if (target < 1)
		target = 1;

	/* Same conditional as the write path: ddca_set_non_table_vcp_value2()
	 * only exists since libddcutil 2.2.6, and configure detects it.  Calling
	 * it unconditionally broke the build against 2.2.1 with "undefined
	 * reference to ddca_set_non_table_vcp_value2" (reported on the PR). */
#ifdef HAVE_DDCUTIL_SET_VCP_VALUE2
	rc = ddca_set_non_table_vcp_value2 (brightness->priv->ddc_handle,
					    GPM_DDC_BRIGHTNESS_CODE,
					    (target >> 8) & 0xff,
					    target & 0xff);
#else
	ddca_enable_verify (FALSE);
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
	rc = ddca_set_non_table_vcp_value (brightness->priv->ddc_handle,
					   GPM_DDC_BRIGHTNESS_CODE,
					   (target >> 8) & 0xff,
					   target & 0xff);
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
#endif
	g_debug ("DDC/CI: kick with %u%% -> rc=%d (%s)",
		 brightness->priv->cache_percentage, rc, ddca_rc_name (rc));

	return rc == DDCRC_OK;
}

/* Runs on the main loop: announces the value the worker just read from the
 * monitor.  Without this the backlight policy keeps its own stored number and
 * the next idle transition would write that over the monitor again. */
static gboolean
gpm_brightness_ddc_announce_cb (gpointer data)
{
	GpmBrightness *brightness = GPM_BRIGHTNESS (data);
	guint          value;

	/* The lock may not exist yet: this can run before the worker had a chance
	 * to create it, and unlocking a mutex that was never locked aborts the
	 * daemon ("Attempt to unlock mutex that was not locked"). */
	if (brightness->priv->ddc_locks_ready) {
		g_mutex_lock (&brightness->priv->ddc_lock);
		value = brightness->priv->cache_percentage;
		g_mutex_unlock (&brightness->priv->ddc_lock);
	} else {
		value = brightness->priv->cache_percentage;
	}

	g_debug ("DDC/CI: adopting %u%% from the monitor", value);
	g_signal_emit (brightness, signals [BRIGHTNESS_CHANGED], 0, value);

	g_object_unref (brightness);
	return G_SOURCE_REMOVE;
}

/* libddcutil is slow on first use: ddca_init() reads its configuration and the
 * display scan probes every i2c bus (measured: ~7 s on this machine).  Doing
 * that when the user switches from gamma to ddc made the first slider move feel
 * dead, so the expensive part is warmed up in the background at daemon start
 * and the scan result is kept for later opens. */
static gboolean ddc_lib_inited = FALSE;
static DDCA_Display_Info_List *ddc_info_cache = NULL;
/* The warm-up thread, the DDC worker and (at startup) the main thread all touch
 * the two globals above; libddcutil's init and its bus scan are not safe to run
 * concurrently with themselves. */
static GMutex ddc_init_lock;

static void
gpm_brightness_ddc_lib_init (void)
{
	DDCA_Status irc;

	g_mutex_lock (&ddc_init_lock);
	if (!ddc_lib_inited) {
		irc = ddca_init (NULL, DDCA_SYSLOG_ERROR, DDCA_INIT_OPTIONS_NONE);
		g_debug ("libddcutil init: rc=%d (%s)", irc, ddca_rc_name (irc));

		/* Only a successful init counts.  Marking the library ready
		 * regardless cached a transient failure - an I2C subsystem that
		 * was not up yet during startup - and then every later call
		 * skipped ddca_init(), leaving the backend dead until the daemon
		 * was restarted.  On failure the next open tries again. */
		if (irc == DDCRC_OK)
			ddc_lib_inited = TRUE;
	}
	g_mutex_unlock (&ddc_init_lock);
}

/* One owner for the scan result, one lock for the lifetime of the pointer.
 *
 * trylock, not lock: the warm-up thread can hold ddc_init_lock for minutes
 * while ddca_init() probes buses that answer nothing (a monitor on an input
 * without DDC/CI, or one that is asleep).  Waiting here means the caller - the
 * D-Bus method that the panel's applet call runs - blocks the daemon's main
 * loop and with it the whole session's brightness UI.  Better to answer
 * "nothing available yet" in 3 s; the warm-up finishes and the next call
 * succeeds. */
static DDCA_Display_Info_List *
gpm_brightness_ddc_info_list (void)
{
	DDCA_Display_Info_List *list;
	gint64                 deadline;

	deadline = g_get_monotonic_time () + 3 * G_USEC_PER_SEC;
	while (!g_mutex_trylock (&ddc_init_lock))
		{
			if (g_get_monotonic_time () > deadline)
				{
					g_debug ("libddcutil still initialising, "
						 "not waiting any longer");
					return NULL;
				}
			g_usleep (20 * 1000);
		}

	if (ddc_info_cache == NULL) {
		DDCA_Status lrc = ddca_get_display_info_list2 (TRUE, &ddc_info_cache);

		/* This return code was the invisible part of the whole failure: when
		 * it fails the cache stays NULL, the open loop prints no
		 * "open attempt" line at all, and the daemon looks like it is
		 * spinning without trying.  Log the code and the count so the next
		 * log tells the truth. */
		g_debug ("DDC display list: rc=%d (%s), %u display(s)",
			 lrc, ddca_rc_name (lrc),
			 ddc_info_cache != NULL ? ddc_info_cache->ct : 0);

		if (lrc != DDCRC_OK || ddc_info_cache == NULL ||
		    ddc_info_cache->ct == 0) {
			if (ddc_info_cache != NULL) {
				ddca_free_display_info_list (ddc_info_cache);
				ddc_info_cache = NULL;
			}
			g_mutex_unlock (&ddc_init_lock);

			/* A monitor that is switched off must not be hammered:
			 * a bus rescan every three seconds for minutes is wasted
			 * work and can upset the driver.  Two seconds is short
			 * enough that the slider works as soon as the monitor is
			 * back. */
			g_usleep (2 * G_USEC_PER_SEC);

			return NULL;
		}
	}
	list = ddc_info_cache;
	g_mutex_unlock (&ddc_init_lock);

	return list;
}

/* Drop the cached display list so the next open rescans the buses.
 *
 * The list is built once and kept, but it is only valid while the monitor is
 * there: measured on this machine, after a long power-off the daemon held a
 * list whose reference no longer opened a working handle - every read failed
 * while ddcutil on the same bus answered 8 reads out of 8, and the daemon
 * stayed "unreachable" until it was restarted.  Rebuilding is expensive (a bus
 * scan), so it only happens on a reopen, never on the normal path.
 *
 * trylock: the warm-up thread may be scanning right now; a failed trylock just
 * means the cache is being rebuilt anyway. */
static void
gpm_brightness_ddc_info_list_drop (void)
{
	if (!g_mutex_trylock (&ddc_init_lock))
		return;

	if (ddc_info_cache != NULL) {
		ddca_free_display_info_list (ddc_info_cache);
		ddc_info_cache = NULL;
	}
	g_mutex_unlock (&ddc_init_lock);
}

static gpointer
gpm_brightness_ddc_warmup (gpointer data)
{
	DDCA_Display_Info_List *list;
	guint                   count = 0;

	gpm_brightness_ddc_lib_init ();

	/* Take the count while the list is still owned: info_list() releases
	 * ddc_init_lock before it returns, so dereferencing the global cache
	 * afterwards raced with a drop that could free it (and the reopen path
	 * frees it on every failed read). */
	list = gpm_brightness_ddc_info_list ();
	if (list != NULL) {
		g_mutex_lock (&ddc_init_lock);
		if (ddc_info_cache != NULL)
			count = ddc_info_cache->ct;
		g_mutex_unlock (&ddc_init_lock);
	}

	g_debug ("DDC/CI warm-up done (%u display(s))", count);
	return NULL;
}

static gboolean
gpm_brightness_ddc_open (GpmBrightness *brightness)
{
	DDCA_Display_Info_List *list;
	gboolean opened = FALSE;

	/* Explicit init: the implicit one ignores the ddcutil configuration file,
	 * and this panel only accepts writes with the i2c source address set
	 * there (0x51) - without it writes reported OK and changed nothing. */
	gpm_brightness_ddc_lib_init ();

	/* The bus answers through the nVidia driver intermittently: a single failed
	 * open is not evidence that the monitor has no DDC/CI. */
	/* The display list is the only route that works here: opening by bus
	 * number identifier returns DDCRC_INVALID_DISPLAY (-3020) on this
	 * libddcutil, measured on a fresh process as well as inside the daemon,
	 * while the CLI - which goes through the list - succeeds.
	 *
	 * A handle opened from a list entry can also outlive the monitor it
	 * described: after a long power-off it opened with DDCRC_OK and then
	 * read nothing.  So each attempt rescans rather than trusting the cached
	 * list. */
	for (gint attempt = 0; attempt < GPM_DDC_OPEN_RETRIES && !opened; attempt++) {
		list = gpm_brightness_ddc_info_list ();

		if (list == NULL) {
			/* No list means no display to open, and without this line
			 * the loop looked like it was doing nothing at all. */
			g_debug ("DDC open attempt %d: no display list", attempt);
		}

		if (list != NULL) {
			for (guint i = 0; i < list->ct && !opened; i++) {
				DDCA_Status rc;

				rc = ddca_open_display2 (list->info[i].dref, TRUE,
							 &brightness->priv->ddc_handle);
				g_debug ("DDC open attempt %d display %u: rc=%d (%s)",
					 attempt, i, rc, ddca_rc_name (rc));
				if (rc == DDCRC_OK && brightness->priv->ddc_handle != NULL)
					opened = TRUE;
			}
		}

		if (!opened) {
			gpm_brightness_ddc_info_list_drop ();
			g_usleep (G_USEC_PER_SEC / 3);
		}
	}

	if (opened) {
		DDCA_Non_Table_Vcp_Value val;

		/* Cache the maximum: reading it on every write costs another round trip
		 * that this driver fails often enough to make the write look broken. */
		brightness->priv->ddc_max = 100;
		for (gint i = 0; i < GPM_DDC_OPEN_RETRIES; i++) {
			if (ddca_get_non_table_vcp_value (brightness->priv->ddc_handle,
							  GPM_DDC_BRIGHTNESS_CODE,
							  &val) == DDCRC_OK) {
				/* mh/ml is the maximum, sh/sl is the current value: measured on
				 * this panel by setting 30 and reading the reply -
				 * mh/ml=100 (maximum), sh/sl=30 (current).  Reading them
				 * the other way round made every value below the maximum
				 * look like corruption. */
				guint max = ((guint) val.mh << 8) | val.ml;
				guint cur = ((guint) val.sh << 8) | val.sl;

				/* A corrupted reply looks like a plausible small maximum
				 * (measured: 33 for a monitor whose maximum is 100), and the
				 * current value then exceeds it.  Take the largest sane reading
				 * over several attempts instead of trusting the first. */
				if (max > 0 && max <= 1000 && cur <= max &&
				    max > brightness->priv->ddc_max)
					brightness->priv->ddc_max = max;
			}
			g_usleep (G_USEC_PER_SEC / 5);
		}
		g_debug ("DDC maximum brightness: %u", brightness->priv->ddc_max);

		/* Read the level straight away and adopt it - but only while nothing
		 * is known yet.  Doing this on every open was a bug: a write that
		 * returns DDCRC_RETRIES makes the daemon reopen the display, the
		 * adopt block then read the monitor's *old* level and announce it,
		 * and the applet pulled the slider back to that old value right
		 * after the user had moved it. */
		if (brightness->priv->cache_trusted)
			return opened;

		for (gint i = 0; i < GPM_DDC_OPEN_RETRIES; i++) {
			if (ddca_get_non_table_vcp_value (brightness->priv->ddc_handle,
							  GPM_DDC_BRIGHTNESS_CODE,
							  &val) == DDCRC_OK) {
				guint max = ((guint) val.mh << 8) | val.ml;
				guint cur = ((guint) val.sh << 8) | val.sl;

				/* Do not let a corrupted reply lower the maximum the
				 * loop above settled on by taking the largest sane
				 * reading.  A wrong maximum silently rescales every
				 * percentage for the rest of the session (measured: a
				 * reply of max=33 for a 100 panel), so a reply whose
				 * maximum disagrees with the known one is treated as
				 * corruption and the next attempt is used. */
				if (max > 0 && max <= 1000 && cur <= max &&
				    (brightness->priv->ddc_max == 0 ||
				     max == brightness->priv->ddc_max)) {
					guint pct = (cur * 100 + max / 2) / max;

					brightness->priv->cache_percentage = pct;
					brightness->priv->cache_trusted = TRUE;
					brightness->priv->ddc_target = pct;
					brightness->priv->ddc_max = max;
					/* Anything queued before the read described a value we
					 * invented, not one the user picked: drop it, or the
					 * worker flushes it right after this and undoes the
					 * adoption (measured: a queued 0% blanked the panel). */
					brightness->priv->ddc_has_work = FALSE;
					brightness->priv->ddc_mismatch_streak = 0;
					brightness->priv->ddc_read_fail_streak = 0;
					g_debug ("DDC current brightness on the monitor: %u%%",
						 pct);
					g_idle_add (gpm_brightness_ddc_announce_cb,
						    g_object_ref (brightness));
					break;
				}
			}
			g_usleep (G_USEC_PER_SEC / 5);
		}
	}

	return opened;
}

static void
gpm_brightness_ddc_mark_op (GpmBrightness *brightness)
{
	brightness->priv->ddc_last_op = g_get_monotonic_time ();
}

/* Writes wait for their turn; reads that come too soon report "use the cache"
 * instead of queueing another transaction on a bus that drops them. */
/* Writes wait for their turn; a read that arrives before the slot is free is
 * SKIPPED, not answered from the cache.
 *
 * Answering with the cache was the reason the daemon went silent after a failed
 * read: ddc_get() reported success, the caller believed it had a fresh value,
 * reset the failure counters, took the "value matches" branch and looped -
 * forever, with the channel stuck and no recovery ever running.  Measured: the
 * log showed two EIO attempts and then nothing at all while the monitor was
 * switched back on and working.
 *
 * %FALSE now means "no bus access this round", and every caller treats it as
 * such. */
static gboolean
gpm_brightness_ddc_slot_free (GpmBrightness *brightness)
{
	gint64 elapsed;

	if (brightness->priv->ddc_last_op == 0)
		return TRUE;

	elapsed = g_get_monotonic_time () - brightness->priv->ddc_last_op;

	return elapsed >= GPM_DDC_MIN_INTERVAL_MS * 1000;
}

/* Writes wait for their turn instead of being dropped. */
static gboolean
gpm_brightness_ddc_ready (GpmBrightness *brightness, gboolean block)
{
	gint64 elapsed;

	if (brightness->priv->ddc_last_op == 0)
		return TRUE;

	elapsed = g_get_monotonic_time () - brightness->priv->ddc_last_op;
	if (elapsed >= GPM_DDC_MIN_INTERVAL_MS * 1000)
		return TRUE;

	if (!block)
		return FALSE;

	g_usleep (GPM_DDC_MIN_INTERVAL_MS * 1000 - elapsed);

	return TRUE;
}

static gboolean
gpm_brightness_ddc_get (GpmBrightness *brightness, guint *percentage,
			gboolean *skipped)
{
	if (skipped != NULL)
		*skipped = FALSE;
	DDCA_Non_Table_Vcp_Value val;
	guint max;
	guint cur;
	gint i;

	if (!gpm_brightness_ddc_slot_free (brightness)) {
		/* No bus access allowed this round.  Report "skipped" so the
		 * caller neither mistakes the cached number for a fresh one nor
		 * starts a recovery - nothing is wrong with the display, the
		 * previous transaction simply has not aged out.  The worker
		 * loops again in two seconds. */
		g_debug ("DDC/CI: read skipped, the bus slot is still busy");
		*percentage = brightness->priv->cache_percentage;
		if (skipped != NULL)
			*skipped = TRUE;
		return FALSE;
	}

	/* No handle means no bus access at all, so go straight to recovery
	 * instead of trying a read that cannot work.  The recovery has to happen
	 * here and not at the call site: the worker's other branch only reopens
	 * while the cache is untrusted, and this path runs with a trusted cache -
	 * measured, the daemon then sat for minutes logging "no display handle
	 * to read from" with no single attempt to open one. */
	if (brightness->priv->ddc_handle == NULL) {
		g_debug ("DDC/CI: no display handle, reopening");

		g_mutex_lock (&brightness->priv->ddc_lock);
		gpm_brightness_ddc_retry_open (brightness);
		g_mutex_unlock (&brightness->priv->ddc_lock);

		if (brightness->priv->ddc_handle == NULL)
			return FALSE;
	}

	for (i = 0; i < GPM_DDC_RETRIES; i++) {
		DDCA_Status rc;

		gpm_brightness_ddc_mark_op (brightness);
		rc = ddca_get_non_table_vcp_value (brightness->priv->ddc_handle,
						   GPM_DDC_BRIGHTNESS_CODE,
						   &val);
		if (rc != DDCRC_OK) {
			g_debug ("DDC read attempt %d: rc=%d (%s)", i, rc,
				 ddca_rc_name (rc));
			continue;
		}

		/* See the note in the open path: mh/ml is the maximum, sh/sl
		 * is the current value, not the other way round. */
		max = ((guint) val.mh << 8) | val.ml;
		cur = ((guint) val.sh << 8) | val.sl;
		if (max == 0)
			max = brightness->priv->ddc_max;

		/* Some monitors answer the read with nonsense while they accept
		 * every write - measured: 167, 222 and 250 from a panel whose VCP
		 * maximum is 100.  Reporting that as a percentage puts the slider
		 * past its end and makes the re-assert logic rewrite the value
		 * forever, so an implausible reply counts as no reply. */
		if (max == 0 || max > 1000 || cur > max) {
			g_debug ("DDC read attempt %d: implausible cur=%u max=%u",
				 i, cur, max);
			continue;
		}

		*percentage = (cur * 100 + max / 2) / max;
		g_debug ("DDC read attempt %d OK: cur=%u max=%u -> %u%%",
			 i, cur, max, *percentage);
		gpm_brightness_ddc_note_success (brightness);
		return TRUE;
	}

	/* One failed round is enough to act on.  The channel this panel leaves
	 * behind after being switched off accepts writes and refuses reads, so
	 * waiting for eight failures only delays recovery by eight bus scans
	 * while the user is already moving the slider.  A reopen plus a kick
	 * costs about a second and changes nothing on screen.
	 *
	 * Called without ddc_lock held (every reader unlocks before it talks to
	 * the bus), so the lock is taken here around the reopen and released
	 * again - retry_open expects to be called with it held. */
	g_debug ("DDC/CI: all %d read attempts failed, starting recovery",
		 GPM_DDC_RETRIES);

	g_mutex_lock (&brightness->priv->ddc_lock);
	gpm_brightness_ddc_retry_open (brightness);
	g_mutex_unlock (&brightness->priv->ddc_lock);

	return FALSE;
}

/* DDC/CI came up (possibly after retrying): the backlight is real now, so undo
 * any gamma dimming the fallback applied in the meantime. */
static gboolean
gpm_brightness_ddc_ready_cb (gpointer data)
{
	GpmBrightness *brightness = data;

	if (brightness->priv->use_gamma) {
		brightness->priv->use_gamma = FALSE;
		gpm_brightness_gamma_apply (brightness, 1.0);
	}

	g_object_unref (brightness);
	return G_SOURCE_REMOVE;
}

/* DDC/CI could not be opened yet.  Do NOT fall back to the gamma ramp: mixing a
 * hardware dimming level with a software ramp leaves the monitor in a state the
 * user cannot reason about, and the panel then needs a power cycle to recover.
 * The worker keeps retrying the hardware path instead. */
static gboolean
gpm_brightness_ddc_failed_cb (gpointer data)
{
	(void) data;

	g_debug ("DDC/CI still unavailable; keeping the hardware path, no gamma fallback");

	g_object_unref (GPM_BRIGHTNESS (data));
	return G_SOURCE_REMOVE;
}

/* DDC/CI work must not run in the main loop: a write costs hundreds of
 * milliseconds, the confirmation waits for the monitor, and reopening a stale
 * handle can take seconds - the whole desktop froze while dragging the slider.
 * The worker owns the handle; the UI only posts the latest value. */
static gpointer
gpm_brightness_ddc_worker (gpointer data)
{
	GpmBrightness *brightness = data;

	gint failures = 0;

	while (!brightness->priv->ddc_stop && brightness->priv->ddc_handle == NULL) {
		if (gpm_brightness_ddc_open (brightness)) {
			g_idle_add (gpm_brightness_ddc_ready_cb,
				    g_object_ref (brightness));
			break;
		}

		/* The monitor answers through this driver when it feels like it:
		 * keep trying in the background instead of giving up for the whole
		 * session.  After a minute without luck, hand the backlight to the
		 * gamma ramp so the user is not left with a dead slider. */
		if (++failures == 12)
			g_idle_add (gpm_brightness_ddc_failed_cb,
				    g_object_ref (brightness));
		g_debug ("DDC/CI still unavailable (attempt %d)", failures);
		g_usleep (5 * G_USEC_PER_SEC);
	}

	g_mutex_lock (&brightness->priv->ddc_lock);

	while (!brightness->priv->ddc_stop || brightness->priv->ddc_has_work) {
		guint target;
		gboolean ok;
		gboolean skipped;
		gboolean retry = FALSE;
		gint64 deadline;

		deadline = g_get_monotonic_time () +
			   (gint64) brightness->priv->ddc_reassert * G_USEC_PER_SEC;

		while (!brightness->priv->ddc_has_work && !brightness->priv->ddc_stop) {
			if (!g_cond_wait_until (&brightness->priv->ddc_cond,
						&brightness->priv->ddc_lock,
						deadline))
				break;	/* nothing new: time to check the monitor */
		}

		/* On shutdown still finish the write that is pending, otherwise a
		 * backend switch leaves the backlight at the old level. */
		if (brightness->priv->ddc_stop && !brightness->priv->ddc_has_work)
			break;

		if (!brightness->priv->ddc_has_work) {
			guint current = 0;
			guint wanted;
			gboolean known;

			/* Nothing was asked for.  Still read the bus, because this is
			 * the only place that notices the monitor went away: with no
			 * value to defend the loop used to skip the read entirely, so
			 * a stale handle was never detected and DDC/CI stayed dead
			 * until the daemon restarted.  With cache_trusted FALSE the
			 * read only refreshes the cache and may reopen the handle. */
			/* A zero is not a level worth defending: it is either the initial
			 * value of the cache or a value that must not be written at all,
			 * so treat it like "nothing known" and only probe. */
			if (!brightness->priv->cache_trusted ||
			    brightness->priv->cache_percentage == 0) {
				guint probe = 0;

				g_mutex_unlock (&brightness->priv->ddc_lock);
				if (gpm_brightness_ddc_get (brightness, &probe, NULL)) {
					g_mutex_lock (&brightness->priv->ddc_lock);
					brightness->priv->cache_percentage = probe;
					brightness->priv->cache_trusted = TRUE;
					brightness->priv->ddc_target = probe;
					gpm_brightness_ddc_note_readable (brightness);
					/* Tell the policy what the monitor really shows, so it
					 * stops defending its own stored number. */
					g_idle_add (gpm_brightness_ddc_announce_cb,
						    g_object_ref (brightness));
					g_debug ("DDC/CI: monitor answered, brightness %u%%",
						 probe);
					/* The loop continues with the lock held: it is
					 * released at the top of the next iteration, and
					 * leaving it unlocked here makes the next unlock
					 * act on a mutex nobody holds - measured, that
					 * aborts the daemon outright. */
					continue;
				}
				g_mutex_lock (&brightness->priv->ddc_lock);
				brightness->priv->ddc_reassert =
					gpm_brightness_ddc_note_unreadable (brightness);
				gpm_brightness_ddc_retry_open (brightness);
				continue;
			}

			wanted = brightness->priv->cache_percentage;

			/* The read talks to the bus: never hold the lock for it. */
			g_mutex_unlock (&brightness->priv->ddc_lock);
			known = gpm_brightness_ddc_get (brightness, &current, &skipped);
			g_mutex_lock (&brightness->priv->ddc_lock);

			if (known)
				gpm_brightness_ddc_note_readable (brightness);

			if (known && current + 2 >= wanted && current <= wanted + 2) {
				brightness->priv->ddc_reassert = GPM_DDC_REASSERT_SECONDS;
				brightness->priv->ddc_mismatch_streak = 0;
				continue;
			}

			/* No readable value.  Rewriting cannot be verified, but not
			 * rewriting at all is worse: this monitor answers reads in
			 * bursts of failures (measured 4 of 12 in a bad spell) while
			 * a write reports success without landing, so with the read
			 * permanently failing the loop sat here forever and the
			 * cached value was never re-sent - the slider moved, the
			 * monitor did not, for as long as the burst lasted.
			 *
			 * Rewrite once every few failed rounds instead of every
			 * round: a write costs a bus transaction, and doing it on
			 * every failure would hammer the monitor while it is
			 * already unwell. */
			if (!known && skipped) {
				/* The bus slot was still busy: nothing was tried and
				 * nothing is wrong.  Come back next round without
				 * touching counters or reopening. */
				brightness->priv->ddc_reassert =
					GPM_DDC_FIRST_WRITE_CHECK;
				continue;
			}

			if (!known) {
				/* Back off while the monitor is gone: two
				 * seconds while it may just be asleep, the
				 * periodic interval once ten rounds in a row
				 * failed.  Without this the worker hammered a
				 * switched-off panel every 1.7 s forever
				 * (measured: ~2100 transactions an hour). */
				brightness->priv->ddc_reassert =
					gpm_brightness_ddc_note_unreadable (brightness);
				gpm_brightness_ddc_retry_open (brightness);

				if (++brightness->priv->ddc_read_fail_streak >= 3) {
					brightness->priv->ddc_read_fail_streak = 0;
					g_debug ("DDC/CI: cannot read the value, "
						 "re-sending %u%% blind", wanted);
					brightness->priv->ddc_target = wanted;
					brightness->priv->ddc_has_work = TRUE;
				}
				continue;
			}

			brightness->priv->ddc_read_fail_streak = 0;

			/* The monitor answered, and with a value that is not the one
			 * just written.  The read above only happens after the
			 * settle delay, so this is not the driver reporting the
			 * previous value: the write really did not land, while
			 * libddcutil returned DDCRC_OK for it.  A new handle is the
			 * only thing that fixes that, so reopen right away instead
			 * of waiting for the mismatch to repeat - measured, three
			 * rounds of backoff left a working monitor looking dead for
			 * half a minute. */
			brightness->priv->ddc_mismatch_streak++;

			if (brightness->priv->ddc_mismatch_streak == 1 ||
			    brightness->priv->ddc_mismatch_streak % 3 == 0) {
				g_debug ("DDC/CI: monitor reports %d%% while %u%% was "
					 "written, reopening the handle (round %u)",
					 (gint) current, wanted,
					 brightness->priv->ddc_mismatch_streak);

				/* Reopening scans the bus and can take seconds:
				 * never hold the lock the D-Bus calls wait on. */
				g_mutex_unlock (&brightness->priv->ddc_lock);
				gpm_brightness_ddc_reopen (brightness);
				g_mutex_lock (&brightness->priv->ddc_lock);
			}

			/* Retry soon while the value has not landed.  Growing the
			 * delay here is what made a monitor that works look
			 * broken: the user moves the slider, nothing happens, and
			 * the retry that would have fixed it is half a minute
			 * away.  Only back off once the mismatch has survived
			 * fifteen rounds - then the monitor is not accepting the
			 * value at all and a transaction every two seconds is
			 * wasted. */
			brightness->priv->ddc_reassert =
				brightness->priv->ddc_mismatch_streak <= 15
				? GPM_DDC_FIRST_WRITE_CHECK
				: GPM_DDC_REASSERT_SECONDS;

			brightness->priv->ddc_target = wanted;
			brightness->priv->ddc_has_work = TRUE;
		}

		brightness->priv->ddc_has_work = FALSE;
		target = brightness->priv->ddc_target;

		g_mutex_unlock (&brightness->priv->ddc_lock);

		ok = gpm_brightness_ddc_set (brightness, target);

		g_mutex_lock (&brightness->priv->ddc_lock);

		/* coalesce: a newer value arrived while we were writing */
		if (ok && !brightness->priv->ddc_has_work) {
			brightness->priv->cache_percentage = target;
			brightness->priv->cache_trusted = TRUE;

			/* Verify every write, soon.  DDCRC_OK only means the
			 * bytes were handed to the driver - measured, a write
			 * that reports OK can leave the monitor untouched - so
			 * the value is not trusted until it has been read back,
			 * and the read is scheduled after the driver's own
			 * one-second staleness window.  Waiting out the periodic
			 * interval instead is what made a moved slider do
			 * nothing for half a minute. */
			brightness->priv->ddc_reassert = GPM_DDC_FIRST_WRITE_CHECK;
			brightness->priv->ddc_last_write_us = g_get_monotonic_time ();
		} else if (!ok && !brightness->priv->ddc_has_work) {
			/* The write did not reach the monitor: it is probably
			 * showing another input, asleep, or the handle went
			 * stale.  Keep the value pending and retry, so the
			 * brightness comes back by itself when the display
			 * returns instead of leaving the slider dead.
			 *
			 * Reopen here as well.  Without this the daemon sat in
			 * this very loop for as long as the monitor was away -
			 * measured, "not writing 100%, there is no display
			 * handle" and "write failed; retrying in 3 s" every
			 * three seconds for half an hour, with not one attempt
			 * to open a display, because only the READ path ever
			 * reopened.  A failed write is just as good evidence
			 * that the handle is gone. */
			brightness->priv->ddc_target = target;
			brightness->priv->ddc_has_work = TRUE;
			retry = TRUE;

			g_debug ("DDC/CI: write failed, reopening the display");
			gpm_brightness_ddc_retry_open (brightness);
		}

		if (brightness->priv->ddc_stop)
			break;

		if (retry) {
			/* Sleep with the lock released, otherwise the UI cannot
			 * post a new value while we wait for the monitor. */
			g_debug ("DDC/CI write failed; retrying in %d s",
				 GPM_DDC_RETRY_SECONDS);
			g_mutex_unlock (&brightness->priv->ddc_lock);
			g_usleep (GPM_DDC_RETRY_SECONDS * G_USEC_PER_SEC);
			g_mutex_lock (&brightness->priv->ddc_lock);
		}
	}

	g_mutex_unlock (&brightness->priv->ddc_lock);

	/* libddcutil ties a display handle to the thread that opened it: closing
	 * it from another thread fails with DDCRC_LOCKED ("Attempting to unlock
	 * display lock owned by different thread"), after which the library shuts
	 * itself down and the next call crashed the daemon in libX11.  The worker
	 * therefore closes its own handle before it exits; finalize() only joins
	 * the thread. */
#ifdef HAVE_DDCUTIL
	if (brightness->priv->ddc_handle != NULL) {
		ddca_close_display (brightness->priv->ddc_handle);
		brightness->priv->ddc_handle = NULL;
	}
#endif

	return NULL;
}

static gboolean
gpm_brightness_ddc_set (GpmBrightness *brightness, guint percentage)
{
	DDCA_Non_Table_Vcp_Value val;
	guint max;
	guint target;
	gint i;

	(void) val;
	max = brightness->priv->ddc_max;
	if (max == 0)
		return FALSE;

	/* Never drive an external monitor to zero.  Unlike a laptop panel there is
	 * no backlight device to switch it back on: 0% looks exactly like a dead
	 * screen, and the only way out is another machine.  Measured twice during
	 * this work - the daemon wrote 0% because its own policy started at zero,
	 * and the display went black.  A monitor's lowest usable level is a few
	 * percent anyway. */
	if (percentage == 0) {
		g_debug ("DDC/CI: refusing to write 0%%, that blanks the monitor");
		return FALSE;
	}

	target = (percentage * max + 50) / 100;

	/* A write through a NULL handle "succeeds": libddcutil answers DDCRC_OK
	 * and nothing reaches the monitor, which made the log claim
	 * "DDC set 100% -> rc=0 (OK)" for nineteen hours while the daemon had no
	 * handle at all.  Fail loudly instead. */
	if (brightness->priv->ddc_handle == NULL) {
		g_debug ("DDC/CI: not writing %u%%, there is no display handle",
			 percentage);
		return FALSE;
	}

	gpm_brightness_ddc_ready (brightness, TRUE);

#ifdef HAVE_DDCUTIL_SET_VCP_VALUE2
	for (i = 0; i < GPM_DDC_RETRIES; i++) {
		DDCA_Status rc;

		/* Never verify: this is what "--noverify" does on the command line and
		 * the only mode that reports success on the nVidia driver. */
		gpm_brightness_ddc_mark_op (brightness);
		rc = ddca_set_non_table_vcp_value2 (brightness->priv->ddc_handle,
						    GPM_DDC_BRIGHTNESS_CODE,
						    (target >> 8) & 0xff,
						    target & 0xff);
#else
	/* libddcutil before 2.2.6 has only the verifying call.  Verification is
	 * exactly what this driver cannot do - it keeps reporting the previous
	 * value for up to a second after a good write - so switch it off.  The
	 * setting is per thread, and every DDC/CI call runs on the worker. */
	ddca_enable_verify (FALSE);

	for (i = 0; i < GPM_DDC_RETRIES; i++) {
		DDCA_Status rc;

		gpm_brightness_ddc_mark_op (brightness);
#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
		rc = ddca_set_non_table_vcp_value (brightness->priv->ddc_handle,
						   GPM_DDC_BRIGHTNESS_CODE,
						   (target >> 8) & 0xff,
						   target & 0xff);
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif
#endif
		g_debug ("DDC set %u%% -> raw %u: rc=%d (%s)", percentage, target, rc,
			 ddca_rc_name (rc));
		if (rc == DDCRC_OK) {
			/* Verification is off, so DDCRC_OK means the bytes went out.
			 * Reading the value back right away is worse than useless on
			 * this driver: it keeps reporting the previous value for up
			 * to a second after a successful write, so every good write
			 * looked lost, the daemon retried and the slider stalled and
			 * snapped back.  Trust the write; the monitor does apply it. */
			gpm_brightness_ddc_note_success (brightness);
			return TRUE;
		}

		/* A handle that saw an error tends to keep failing; reopen it. */
		ddca_close_display (brightness->priv->ddc_handle);
		brightness->priv->ddc_handle = NULL;
		if (!gpm_brightness_ddc_open (brightness))
			return FALSE;
	}

	/* Nothing was confirmed.  Ask the monitor what it actually has, so the UI
	 * shows the truth instead of the value we hoped for: roughly half of the
	 * writes on this driver are dropped, and a slider that lies is worse than
	 * one that snaps back.  An implausible reply is not the truth, though -
	 * keep the value we asked for instead of putting a nonsense percentage
	 * on the slider. */
	{
		DDCA_Non_Table_Vcp_Value back;

		if (ddca_get_non_table_vcp_value (brightness->priv->ddc_handle,
						  GPM_DDC_BRIGHTNESS_CODE,
						  &back) == DDCRC_OK) {
			guint max = brightness->priv->ddc_max;
			/* mh/ml is the maximum, sh/sl is the current value - the
			 * same order gpm_brightness_ddc_get() uses.  Reading the
			 * current value out of mh/ml here made this path store
			 * ~100% no matter what the panel showed, set
			 * cache_trusted, and then defend 100% against a monitor
			 * sitting at 40 with a rewrite every two seconds. */
			guint rmax = ((guint) back.mh << 8) | back.ml;
			guint cur = ((guint) back.sh << 8) | back.sl;

			if (rmax == 0 || rmax > 1000 || cur > rmax) {
				g_debug ("DDC read is nonsense (cur %u, max %u); "
					 "keeping %u%%", cur, rmax, percentage);
				return FALSE;
			}

			max = rmax;

			g_mutex_lock (&brightness->priv->ddc_lock);
			brightness->priv->cache_percentage = (cur * 100 + max / 2) / max;
			brightness->priv->cache_trusted = TRUE;
			g_mutex_unlock (&brightness->priv->ddc_lock);

			g_debug ("DDC write not confirmed; monitor reports %u%%",
				 brightness->priv->cache_percentage);
			return FALSE;
		}
	}

	g_debug ("DDC write sent %d times, monitor unreadable", GPM_DDC_RETRIES);
	return TRUE;
}
#endif /* HAVE_DDCUTIL */

/**
 * gpm_brightness_gamma_apply:
 * @brightness: the brightness object
 * @level: 0.0 .. 1.0, where 1.0 leaves the output untouched
 *
 * Scales every active CRTC's gamma ramp, i.e. exactly what
 * "xrandr --output <out> --brightness <level>" does.  This is the only way to
 * dim a desktop monitor whose output carries no "Backlight" property.
 *
 * Return value: %TRUE if at least one CRTC was programmed
 **/
static gboolean
gpm_brightness_gamma_apply (GpmBrightness *brightness, gdouble level)
{
	XRRScreenResources *resources;
	GdkDisplay *display;
	gboolean applied = FALSE;
	gint i;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

#ifdef HAVE_WAYLAND
	/* Wayland session: no X ramp, push the LUT through wlr-gamma-control.
	 * This must key off the session, not the GDK backend: an applet running
	 * through Xwayland is an X11 client and XRRSetCrtcGamma would only
	 * touch Xwayland's own output. */
	if (gpm_brightness_wayland_session ()) {
		level = CLAMP (level, GPM_GAMMA_MIN_LEVEL, 1.0);
		return gpm_gamma_wayland_apply ((guint) (level * 100.0 + 0.5));
	}
#endif

	/* The root window exists only after the X11 branch of init ran.  Callers
	 * like gpm_brightness_start_ddc() reset the ramp early, and touching
	 * GDK_WINDOW_XID(NULL) asserts and then segfaults in libX11. */
	if (brightness->priv->root_window == NULL ||
	    !GDK_IS_X11_WINDOW (brightness->priv->root_window))
		return FALSE;

	level = CLAMP (level, GPM_GAMMA_MIN_LEVEL, 1.0);

	/* A CRTC that cannot take a ramp answers with an X error, and an untrapped
	 * X error kills the daemon; skip such CRTCs instead of dying. */
	display = gdk_display_get_default ();
	gdk_x11_display_error_trap_push (display);

	resources = XRRGetScreenResourcesCurrent (brightness->priv->dpy,
						  GDK_WINDOW_XID (brightness->priv->root_window));
	if (resources == NULL) {
		gdk_x11_display_error_trap_pop_ignored (display);
		return FALSE;
	}

	for (i = 0; i < resources->ncrtc; i++) {
		XRRCrtcInfo *crtc_info;
		XRRCrtcGamma *gamma;
		gint size;
		gint j;

		crtc_info = XRRGetCrtcInfo (brightness->priv->dpy, resources, resources->crtcs[i]);
		if (crtc_info == NULL)
			continue;
		if (crtc_info->mode == None) {
			/* disabled CRTC: nothing on screen to dim */
			XRRFreeCrtcInfo (crtc_info);
			continue;
		}

		size = XRRGetCrtcGammaSize (brightness->priv->dpy, resources->crtcs[i]);
		if (size <= 0) {
			XRRFreeCrtcInfo (crtc_info);
			continue;
		}

		gamma = XRRAllocGamma (size);
		for (j = 0; j < size; j++) {
			gdouble ramp = (size > 1) ? (gdouble) j / (size - 1) : 0.0;
			guint16 value = (guint16) (ramp * level * 65535.0 + 0.5);

			gamma->red[j] = value;
			gamma->green[j] = value;
			gamma->blue[j] = value;
		}

		XRRSetCrtcGamma (brightness->priv->dpy, resources->crtcs[i], gamma);
		XRRFreeGamma (gamma);
		XRRFreeCrtcInfo (crtc_info);
		applied = TRUE;
	}

	XRRFreeScreenResources (resources);
	XSync (brightness->priv->dpy, False);

	if (gdk_x11_display_error_trap_pop (display))
		g_debug ("X error while programming the gamma ramp");

	return applied;
}

/**
 * gpm_brightness_output_get_limits:
 **/
static gboolean
gpm_brightness_output_get_limits (GpmBrightness *brightness, RROutput output,
					 guint *min, guint *max)
{
	XRRPropertyInfo *info;
	gboolean ret = TRUE;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	info = XRRQueryOutputProperty (brightness->priv->dpy, output, brightness->priv->backlight);
	if (info == NULL) {
		g_debug ("could not get output property");
		return FALSE;
	}
	if (!info->range || info->num_values != 2) {
		g_debug ("was not range");
		ret = FALSE;
		goto out;
	}
	*min = info->values[0];
	*max = info->values[1];
out:
	XFree (info);
	return ret;
}

/**
 * gpm_brightness_output_get_percentage:
 **/
static gboolean
gpm_brightness_output_get_percentage (GpmBrightness *brightness, RROutput output)
{
	guint cur;
	gboolean ret;
	guint min, max;
	guint percentage;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	ret = gpm_brightness_output_get_internal (brightness, output, &cur);
	if (!ret)
		return FALSE;
	ret = gpm_brightness_output_get_limits (brightness, output, &min, &max);
	if (!ret || min == max)
		return FALSE;
	g_debug ("hard value=%u, min=%u, max=%u", cur, min, max);
	percentage = egg_discrete_to_percent (cur, (max-min)+1);
	g_debug ("percentage %u", percentage);
	brightness->priv->shared_value = percentage;
	return TRUE;
}

/**
 * gpm_brightness_output_down:
 **/
static gboolean
gpm_brightness_output_down (GpmBrightness *brightness, RROutput output)
{
	guint cur;
	guint step;
	gboolean ret;
	guint min, max;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	ret = gpm_brightness_output_get_internal (brightness, output, &cur);
	if (!ret)
		return FALSE;
	ret = gpm_brightness_output_get_limits (brightness, output, &min, &max);
	if (!ret || min == max)
		return FALSE;
	g_debug ("hard value=%u, min=%u, max=%u", cur, min, max);
	if (cur == min) {
		g_debug ("already min");
		return TRUE;
	}
	step = gpm_brightness_get_step ((max-min)+1);
	if (cur < step) {
		g_debug ("truncating to %u", min);
		cur = min;
	} else {
		cur -= step;
	}
	ret = gpm_brightness_output_set_internal (brightness, output, cur);
	return ret;
}

/**
 * gpm_brightness_output_up:
 **/
static gboolean
gpm_brightness_output_up (GpmBrightness *brightness, RROutput output)
{
	guint cur;
	gboolean ret;
	guint min, max;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	ret = gpm_brightness_output_get_internal (brightness, output, &cur);
	if (!ret)
		return FALSE;
	ret = gpm_brightness_output_get_limits (brightness, output, &min, &max);
	if (!ret || min == max)
		return FALSE;
	g_debug ("hard value=%u, min=%u, max=%u", cur, min, max);
	if (cur == max) {
		g_debug ("already max");
		return TRUE;
	}
	cur += gpm_brightness_get_step ((max-min)+1);
	if (cur > max) {
		g_debug ("truncating to %u", max);
		cur = max;
	}
	ret = gpm_brightness_output_set_internal (brightness, output, cur);
	return ret;
}

/**
 * gpm_brightness_output_set:
 **/
static gboolean
gpm_brightness_output_set (GpmBrightness *brightness, RROutput output)
{
	guint cur;
	gboolean ret;
	guint min, max;
	gint i;
	gint shared_value_abs;
	guint step;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	ret = gpm_brightness_output_get_internal (brightness, output, &cur);
	if (!ret)
		return FALSE;
	ret = gpm_brightness_output_get_limits (brightness, output, &min, &max);
	if (!ret || min == max)
		return FALSE;

	shared_value_abs = egg_discrete_from_percent (brightness->priv->shared_value, (max-min)+1);
	g_debug ("percent=%u, absolute=%i", brightness->priv->shared_value, shared_value_abs);

	g_debug ("hard value=%u, min=%u, max=%u", cur, min, max);
	if (shared_value_abs > (gint) max)
		shared_value_abs = max;
	if (shared_value_abs < (gint) min)
		shared_value_abs = min;
	if ((gint) cur == shared_value_abs) {
		g_debug ("already set %u", cur);
		return TRUE;
	}

	/* step the correct way */
	if ((gint) cur < shared_value_abs) {
		/* some adaptors have a large number of steps */
		step = gpm_brightness_get_step (shared_value_abs - cur);
		g_debug ("using step of %u", step);

		/* going up */
		for (i=cur; i<=shared_value_abs; i+=step) {
			ret = gpm_brightness_output_set_internal (brightness, output, i);
			if (!ret)
				break;
			if ((gint) cur != shared_value_abs)
				g_usleep (1000 * GPM_BRIGHTNESS_DIM_INTERVAL);
		}
	} else {
		/* some adaptors have a large number of steps */
		step = gpm_brightness_get_step (cur - shared_value_abs);
		g_debug ("using step of %u", step);

		/* going down */
		for (i=cur; i>=shared_value_abs; i-=step) {
			ret = gpm_brightness_output_set_internal (brightness, output, i);
			if (!ret)
				break;
			if ((gint) cur != shared_value_abs)
				g_usleep (1000 * GPM_BRIGHTNESS_DIM_INTERVAL);
		}
	}
	return TRUE;
}

/**
 * gpm_brightness_foreach_resource:
 **/
static gboolean
gpm_brightness_foreach_resource (GpmBrightness *brightness, GpmXRandROp op, XRRScreenResources *resources)
{
	gint i;
	gboolean ret;
	gboolean success_any = FALSE;
	RROutput output;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* do for each output */
	for (i=0; i<resources->noutput; i++) {
		output = resources->outputs[i];
		g_debug ("resource %i of %i", i+1, resources->noutput);
		if (op==ACTION_BACKLIGHT_GET) {
			ret = gpm_brightness_output_get_percentage (brightness, output);
		} else if (op==ACTION_BACKLIGHT_INC) {
			ret = gpm_brightness_output_up (brightness, output);
		} else if (op==ACTION_BACKLIGHT_DEC) {
			ret = gpm_brightness_output_down (brightness, output);
		} else if (op==ACTION_BACKLIGHT_SET) {
			ret = gpm_brightness_output_set (brightness, output);
		} else {
			ret = FALSE;
			g_warning ("op not known");
		}
		if (ret) {
			success_any = TRUE;
		}
	}
	return success_any;
}

/**
 * gpm_brightness_foreach_screen:
 **/
static gboolean
gpm_brightness_foreach_screen (GpmBrightness *brightness, GpmXRandROp op)
{
	guint i;
	guint length;
	XRRScreenResources *resource;
	gboolean ret;
	gboolean success_any = FALSE;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* Return immediately if we can't use XRandR */
	if (!brightness->priv->has_extension)
		return FALSE;

#ifdef HAVE_DDCUTIL
	/* Real monitor brightness first; drop to the gamma ramp if the monitor
	 * stops answering mid-session. */
	if (brightness->priv->use_ddc) {
		gboolean ok = FALSE;

		switch (op) {
		case ACTION_BACKLIGHT_GET:
			/* The worker owns the bus; never block the UI on a read. */
			brightness->priv->shared_value = brightness->priv->cache_percentage;
			return TRUE;
		case ACTION_BACKLIGHT_SET:
			/* 0% blanks the panel and is refused by the write path, so
			 * queueing it only makes the worker retry forever while
			 * the D-Bus call reports success. */
			if (brightness->priv->shared_value < 1)
				brightness->priv->shared_value = 1;

			g_mutex_lock (&brightness->priv->ddc_lock);
			brightness->priv->ddc_target = brightness->priv->shared_value;
			brightness->priv->ddc_has_work = TRUE;
			/* a fresh user request deserves a prompt check again */
			brightness->priv->ddc_reassert = GPM_DDC_REASSERT_SECONDS;
			g_cond_signal (&brightness->priv->ddc_cond);
			g_mutex_unlock (&brightness->priv->ddc_lock);
			ok = TRUE;
			break;
		case ACTION_BACKLIGHT_INC:
		case ACTION_BACKLIGHT_DEC:
			{
				guint current;

				gint next;

				current = brightness->priv->cache_percentage;
				next = (op == ACTION_BACKLIGHT_INC)
					? MIN ((gint) current + 10, 100)
					: MAX ((gint) current - 10, 0);

				/* 0% is refused by gpm_brightness_ddc_set() - the panel
				 * blanks - so queueing it means the worker retries the
				 * same impossible write forever while the D-Bus call
				 * reports success.  Stop at 1%. */
				if (next < 1 && brightness->priv->use_ddc)
					next = 1;

				brightness->priv->shared_value = (guint) next;
				g_mutex_lock (&brightness->priv->ddc_lock);
				brightness->priv->ddc_target = (guint) next;
				brightness->priv->ddc_has_work = TRUE;
				g_cond_signal (&brightness->priv->ddc_cond);
				g_mutex_unlock (&brightness->priv->ddc_lock);
				ok = TRUE;
			}
			break;
		default:
			break;
		}

		if (ok) {
			brightness->priv->hw_changed = TRUE;
			return TRUE;
		}

		/* Never mix the two backends.  A gamma "top-up" on top of a
		 * backlight that was only partly applied leaves the user with two
		 * dimmers and no way to tell which one is at fault; the monitor keeps
		 * whatever it has and the caller sees the failure. */
		g_debug ("DDC/CI write was not confirmed; leaving the backlight alone");
		return FALSE;
	}
#endif

	/* Desktop monitor: no per-output property to write, so the gamma ramp is
	 * the hardware.  The value is kept here because a gamma ramp has no
	 * "current brightness" to read back. */
	if (brightness->priv->use_gamma) {
		gdouble step = 10.0 / 100.0;

		switch (op) {
		case ACTION_BACKLIGHT_GET:
			brightness->priv->shared_value =
				(guint) (brightness->priv->gamma_level * 100.0 + 0.5);
			return TRUE;
		case ACTION_BACKLIGHT_SET:
			brightness->priv->gamma_level =
				CLAMP (brightness->priv->shared_value / 100.0,
				       GPM_GAMMA_MIN_LEVEL, 1.0);
			brightness->priv->shared_value =
				MAX (brightness->priv->shared_value,
				     (guint) (GPM_GAMMA_MIN_LEVEL * 100.0 + 0.5));
			break;
		case ACTION_BACKLIGHT_INC:
			brightness->priv->gamma_level =
				CLAMP (brightness->priv->gamma_level + step,
				       GPM_GAMMA_MIN_LEVEL, 1.0);
			brightness->priv->shared_value =
				(guint) (brightness->priv->gamma_level * 100.0 + 0.5);
			break;
		case ACTION_BACKLIGHT_DEC:
			brightness->priv->gamma_level =
				CLAMP (brightness->priv->gamma_level - step,
				       GPM_GAMMA_MIN_LEVEL, 1.0);
			brightness->priv->shared_value =
				(guint) (brightness->priv->gamma_level * 100.0 + 0.5);
			break;
		default:
			return FALSE;
		}

		if (gpm_brightness_gamma_apply (brightness, brightness->priv->gamma_level)) {
			brightness->priv->hw_changed = TRUE;
			return TRUE;
		}
		return FALSE;
	}

	/* do for each screen */
	length = brightness->priv->resources->len;
	for (i=0; i<length; i++) {
		resource = (XRRScreenResources *) g_ptr_array_index (brightness->priv->resources, i);
		g_debug ("using resource %p", resource);
		ret = gpm_brightness_foreach_resource (brightness, op, resource);
		if (ret)
			success_any = TRUE;
	}
	XSync (brightness->priv->dpy, False);
	return success_any;
}

static void gpm_brightness_may_have_changed (GpmBrightness *brightness);

/**
 * gpm_brightness_filter_xevents:
 **/
static GdkFilterReturn
gpm_brightness_filter_xevents (GdkXEvent *xevent, GdkEvent *event, gpointer data)
{
	GpmBrightness *brightness = GPM_BRIGHTNESS (data);
	XEvent *xev = (XEvent *) xevent;

	/* A GDK filter sees EVERY X event this client receives, and reading the
	 * ramp costs a round trip per CRTC (~30 ms measured).  Reacting to all
	 * of them buried the main loop under a compiz session: SetBrightness
	 * queued behind thousands of pointless reads and the slider lagged by
	 * 6-10 s.  Only the RandR events we selected are interesting. */
	if (xev == NULL || brightness->priv->rr_event_base == 0)
		return GDK_FILTER_CONTINUE;

	if (xev->type != brightness->priv->rr_event_base + RRNotify &&
	    xev->type != brightness->priv->rr_event_base + RRScreenChangeNotify)
		return GDK_FILTER_CONTINUE;

	gpm_brightness_may_have_changed (brightness);
	return GDK_FILTER_CONTINUE;
}

static void gpm_brightness_update_cache (GpmBrightness *brightness);

/**
 * gpm_brightness_monitors_changed:
 **/
static void
gpm_brightness_monitors_changed (GdkScreen *screen, GpmBrightness *brightness)
{
	g_return_if_fail (GPM_IS_BRIGHTNESS (brightness));
	gpm_brightness_update_cache (brightness);
}

/**
 * gpm_brightness_update_cache:
 **/
static void
gpm_brightness_update_cache (GpmBrightness *brightness)
{
	guint length;
	Window root;
	GdkScreen *gscreen;
	GdkDisplay *display;
	XRRScreenResources *resource;

	g_return_if_fail (GPM_IS_BRIGHTNESS (brightness));

	/* Same guard as init(): the cache is pure XRandR state, and the ddc and
	 * kernel backends never open an X display. */
	if (brightness->priv->dpy == NULL ||
	    gdk_display_get_default () == NULL ||
	    !GDK_IS_X11_DISPLAY (gdk_display_get_default ()))
		return;

	/* invalidate and remove all the previous entries */
	length = brightness->priv->resources->len;
	if (length > 0)
		g_ptr_array_set_size (brightness->priv->resources, 0);

	display = gdk_display_get_default ();
	gscreen = gdk_display_get_default_screen (display);

	/* if we have not setup the changed on the monitor, set it here */
	if (g_object_get_data (G_OBJECT (gscreen), "gpk-set-monitors-changed") == NULL) {
		g_debug ("watching ::monitors_changed on %p", gscreen);
		g_object_set_data (G_OBJECT (gscreen), "gpk-set-monitors-changed", (gpointer) "true");
		g_signal_connect (G_OBJECT (gscreen), "monitors_changed",
				  G_CALLBACK (gpm_brightness_monitors_changed), brightness);
	}

	root = RootWindow (brightness->priv->dpy, 0);

	gdk_x11_display_error_trap_push (display);
	resource = XRRGetScreenResourcesCurrent (brightness->priv->dpy, root);
	if (gdk_x11_display_error_trap_pop (display) || resource == NULL) {
		g_warning ("failed to XRRGetScreenResourcesCurrent");
	}

	if (resource != NULL) {
		g_debug ("adding resource %p", resource);
		g_ptr_array_add (brightness->priv->resources, resource);
	}
}

#endif /* HAVE_X11 */

/**
 * gpm_brightness_trust_cache:
 * @brightness: This brightness class instance
 * Return value: if we can trust the cache
 **/
static gboolean
gpm_brightness_trust_cache (GpmBrightness *brightness)
{
	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);
	/* only return the cached value if the cache is trusted and we have change events */
	if (brightness->priv->cache_trusted && brightness->priv->has_changed_events) {
		g_debug ("using cache for value %u (okay)", brightness->priv->cache_percentage);
		return TRUE;
	}

	/* can we trust that if we set a value 5 minutes ago, will it still be valid now?
	 * if we have multiple things setting policy on the workstation, e.g. fast user switching
	 * or kpowersave, then this will be invalid -- this logic may be insane */
	if (GPM_SOLE_SETTER_USE_CACHE && brightness->priv->cache_trusted) {
		g_debug ("using cache for value %u (probably okay)", brightness->priv->cache_percentage);
		return TRUE;
	}
	return FALSE;
}

/* Re-apply the value that failed to reach the hardware.  A Wayland output
 * disappears when the monitor is switched to another input and comes back
 * later; without this the user had to move the slider again to get the old
 * brightness back. */
static gboolean
gpm_brightness_retry_cb (gpointer data)
{
	GpmBrightness *brightness = GPM_BRIGHTNESS (data);

	brightness->priv->retry_id = 0;
	g_debug ("re-applying brightness %u%%", brightness->priv->retry_percentage);
	gpm_brightness_set (brightness, brightness->priv->retry_percentage, NULL);

	return G_SOURCE_REMOVE;
}

static void
gpm_brightness_schedule_retry (GpmBrightness *brightness, guint percentage)
{
	brightness->priv->retry_percentage = percentage;

	if (brightness->priv->retry_id != 0)
		return;

	brightness->priv->retry_id =
		g_timeout_add_seconds (GPM_GAMMA_RETRY_SECONDS,
				       gpm_brightness_retry_cb,
				       brightness);
}

/**
 * gpm_brightness_set:
 * @brightness: This brightness class instance
 * @percentage: The percentage brightness
 * @hw_changed: If the hardware was changed, i.e. the brightness changed
 * Return value: %TRUE if success, %FALSE if there was an error
 **/
gboolean
gpm_brightness_set (GpmBrightness *brightness, guint percentage, gboolean *hw_changed)
{
	gboolean ret = FALSE;
	gboolean trust_cache;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* can we check the new value with the cache? */
	trust_cache = gpm_brightness_trust_cache (brightness);
	if (trust_cache && percentage == brightness->priv->cache_percentage) {
		g_debug ("not setting the same value %u", percentage);
		return TRUE;
	}

	/* set the value we want */
#ifdef HAVE_X11
	brightness->priv->shared_value = percentage;
#endif

	/* reset to not-changed */
	brightness->priv->hw_changed = FALSE;

#ifdef HAVE_X11
	ret = gpm_brightness_foreach_screen (brightness, ACTION_BACKLIGHT_SET);
#endif

	/* legacy fallback (sysfs) - pointless once DDC/CI owns the backlight */
	if (!ret && !brightness->priv->use_ddc) {
		if (brightness->priv->extension_levels < 0)
			brightness->priv->extension_levels = gpm_brightness_helper_get_value ("get-max-brightness");
		brightness->priv->extension_current = egg_discrete_from_percent (percentage, brightness->priv->extension_levels+1);
		ret = gpm_brightness_helper_set_value ("set-brightness", brightness->priv->extension_current);
	}

	/* The ramp could not be pushed (output gone, compositor refused): keep
	 * trying, the display may come back. */
	if (!ret && brightness->priv->use_gamma)
		gpm_brightness_schedule_retry (brightness, percentage);

	/* did the hardware have to be modified? */
	if (ret && hw_changed != NULL)
		*hw_changed = brightness->priv->hw_changed;

	/* we did something to the hardware, so untrusted */
	if (ret)
		brightness->priv->cache_trusted = FALSE;

#ifdef HAVE_DDCUTIL
	/* ...except over DDC/CI: the monitor answers a read-back with EIO as often as
	 * not on the nVidia driver, so remember what was just written instead of
	 * asking it again and reporting a stale value. */
	if (ret && brightness->priv->use_ddc) {
		brightness->priv->cache_percentage = percentage;
		brightness->priv->cache_trusted = TRUE;
	}
#endif

	/* Announce the change.  Until now the signal was only produced from X
	 * events, so a reset done by the daemon itself (switching the backend
	 * resets everything to 100%) never reached the applet and its slider kept
	 * showing a level that was no longer applied. */
	if (ret)
		gpm_brightness_may_have_changed (brightness);

	return ret;
}

/**
 * gpm_brightness_get:
 * @brightness: This brightness class instance
 * Return value: The percentage brightness, or -1 for no hardware or error
 *
 * Gets the current (or at least what this class thinks is current) percentage
 * brightness. This is quick as no HAL inquiry is done.
 **/
gboolean
gpm_brightness_get (GpmBrightness *brightness, guint *percentage)
{
	gboolean ret = FALSE;
	gboolean trust_cache;
	guint percentage_local;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);
	g_return_val_if_fail (percentage != NULL, FALSE);

	/* can we use the cache? */
	trust_cache = gpm_brightness_trust_cache (brightness);
	if (trust_cache) {
		*percentage = brightness->priv->cache_percentage;
		return TRUE;
	}

	/* get the brightness from hardware -- slow */
#ifdef HAVE_X11
	ret = gpm_brightness_foreach_screen (brightness, ACTION_BACKLIGHT_GET);
	percentage_local = brightness->priv->shared_value;
#endif

	/* legacy fallback (sysfs) - pointless once DDC/CI owns the backlight */
	if (!ret && !brightness->priv->use_ddc) {
		if (brightness->priv->extension_levels < 0)
			brightness->priv->extension_levels = gpm_brightness_helper_get_value ("get-max-brightness");
		brightness->priv->extension_current = gpm_brightness_helper_get_value ("get-brightness");
		percentage_local = egg_discrete_to_percent (brightness->priv->extension_current, brightness->priv->extension_levels+1);
		ret = TRUE;
	}

	/* valid? */
	if (percentage_local > 100) {
		g_warning ("percentage value of %u will be truncated", percentage_local);
		percentage_local = 100;
	}

	/* a new value is always trusted if the method and checks succeed */
	if (ret) {
		brightness->priv->cache_percentage = percentage_local;
		brightness->priv->cache_trusted = TRUE;
		*percentage = percentage_local;
	} else {
		brightness->priv->cache_trusted = FALSE;
	}
	return ret;
}

/**
 * gpm_brightness_up:
 * @brightness: This brightness class instance
 * @hw_changed: If the hardware was changed, i.e. the brightness changed
 * Return value: %TRUE if success, %FALSE if there was an error
 *
 * If possible, put the brightness of the LCD up one unit.
 **/
gboolean
gpm_brightness_up (GpmBrightness *brightness, gboolean *hw_changed)
{
	gboolean ret = FALSE;
	guint step;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* reset to not-changed */
	brightness->priv->hw_changed = FALSE;

#ifdef HAVE_X11
	ret = gpm_brightness_foreach_screen (brightness, ACTION_BACKLIGHT_INC);
#endif

	/* did the hardware have to be modified? */
	if (ret && hw_changed != NULL)
		*hw_changed = brightness->priv->hw_changed;

	/* we did something to the hardware, so untrusted */
	if (ret)
		brightness->priv->cache_trusted = FALSE;

	/* legacy fallback (sysfs) - pointless once DDC/CI owns the backlight */
	if (!ret && !brightness->priv->use_ddc) {
		if (brightness->priv->extension_levels < 0)
			brightness->priv->extension_levels = gpm_brightness_helper_get_value ("get-max-brightness");
		brightness->priv->extension_current = gpm_brightness_helper_get_value ("get-brightness");

		/* increase by the step, limiting to the maximum possible levels */
		if (brightness->priv->extension_current < brightness->priv->extension_levels) {
			step = gpm_brightness_get_step (brightness->priv->extension_levels);
			brightness->priv->extension_current += step;
			if (brightness->priv->extension_current > brightness->priv->extension_levels)
				brightness->priv->extension_current = brightness->priv->extension_levels;
			ret = gpm_brightness_helper_set_value ("set-brightness", brightness->priv->extension_current);
		}
		if (hw_changed != NULL)
			*hw_changed = ret;
		brightness->priv->cache_trusted = FALSE;
		goto out;
	}
out:
	return ret;
}

/**
 * gpm_brightness_down:
 * @brightness: This brightness class instance
 * @hw_changed: If the hardware was changed, i.e. the brightness changed
 * Return value: %TRUE if success, %FALSE if there was an error
 *
 * If possible, put the brightness of the LCD down one unit.
 **/
gboolean
gpm_brightness_down (GpmBrightness *brightness, gboolean *hw_changed)
{
	gboolean ret = FALSE;
	guint step;

	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* reset to not-changed */
	brightness->priv->hw_changed = FALSE;

#ifdef HAVE_X11
	ret = gpm_brightness_foreach_screen (brightness, ACTION_BACKLIGHT_DEC);
#endif

	/* did the hardware have to be modified? */
	if (ret && hw_changed != NULL)
		*hw_changed = brightness->priv->hw_changed;

	/* we did something to the hardware, so untrusted */
	if (ret)
		brightness->priv->cache_trusted = FALSE;

	/* legacy fallback (sysfs) - pointless once DDC/CI owns the backlight */
	if (!ret && !brightness->priv->use_ddc) {
		if (brightness->priv->extension_levels < 0)
			brightness->priv->extension_levels = gpm_brightness_helper_get_value ("get-max-brightness");
		brightness->priv->extension_current = gpm_brightness_helper_get_value ("get-brightness");

		/* decrease by the step, limiting to zero */
		if (brightness->priv->extension_current > 0) {
			step = gpm_brightness_get_step (brightness->priv->extension_levels);
			brightness->priv->extension_current -= step;
			if (brightness->priv->extension_current < 0)
				brightness->priv->extension_current = 0;
			ret = gpm_brightness_helper_set_value ("set-brightness", brightness->priv->extension_current);
		}
		if (hw_changed != NULL)
			*hw_changed = ret;
		brightness->priv->cache_trusted = FALSE;
		goto out;
	}
out:
	return ret;
}

/**
 * gpm_brightness_may_have_changed:
 **/
static void
gpm_brightness_may_have_changed (GpmBrightness *brightness)
{
	gboolean ret;
	guint percentage;
	ret = gpm_brightness_get (brightness, &percentage);
	if (!ret) {
		g_warning ("failed to get output");
		return;
	}
	g_debug ("emitting brightness-changed (%u)", percentage);
	g_signal_emit (brightness, signals [BRIGHTNESS_CHANGED], 0, percentage);
}

/**
 * gpm_brightness_has_hw:
 **/
gboolean
gpm_brightness_has_hw (GpmBrightness *brightness)
{
	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);

	/* use XRandR first */
#ifdef HAVE_X11
	if (brightness->priv->has_extension)
		return TRUE;
#endif

	/* fallback to legacy access */
	if (brightness->priv->extension_levels < 0)
		brightness->priv->extension_levels = gpm_brightness_helper_get_value ("get-max-brightness");
	if (brightness->priv->extension_levels > 0)
		return TRUE;
	return FALSE;
}

/**
 * gpm_brightness_get_property:
 **/
static void
gpm_brightness_get_property (GObject    *object,
			     guint       prop_id,
			     GValue     *value,
			     GParamSpec *pspec)
{
	GpmBrightness *brightness = GPM_BRIGHTNESS (object);

	switch (prop_id) {
	case PROP_MONITOR_REACHABLE:
		/* Read without ddc_lock: the worker only ever writes a word here,
		 * and taking the lock from the D-Bus path would block the whole
		 * call for the length of a bus transaction. */
		g_value_set_boolean (value, brightness->priv->ddc_reachable);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID (object, prop_id, pspec);
		break;
	}
}

gboolean
gpm_brightness_get_monitor_reachable (GpmBrightness *brightness)
{
	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), TRUE);
	return brightness->priv->ddc_reachable;
}

gboolean
gpm_brightness_uses_ddc (GpmBrightness *brightness)
{
	g_return_val_if_fail (GPM_IS_BRIGHTNESS (brightness), FALSE);
	return brightness->priv->use_ddc;
}

static void
gpm_brightness_finalize (GObject *object)
{
	GpmBrightness *brightness;
	g_return_if_fail (object != NULL);
	g_return_if_fail (GPM_IS_BRIGHTNESS (object));
	brightness = GPM_BRIGHTNESS (object);
	if (brightness->priv->retry_id != 0) {
		g_source_remove (brightness->priv->retry_id);
		brightness->priv->retry_id = 0;
	}
#ifdef HAVE_DDCUTIL
	gpm_brightness_ddc_stop (brightness);
	/* No ddca_close_display() here: the worker closed its own handle before
	 * exiting, and libddcutil refuses to release a display from any other
	 * thread (DDCRC_LOCKED, then "libddcutil terminating"). */
#endif
#ifdef HAVE_X11
	if (brightness->priv->resources != NULL)
		g_ptr_array_unref (brightness->priv->resources);
	if (brightness->priv->root_window != NULL)
		gdk_window_remove_filter (brightness->priv->root_window,
					  gpm_brightness_filter_xevents, brightness);
#endif
	G_OBJECT_CLASS (gpm_brightness_parent_class)->finalize (object);
}

/**
 * gpm_brightness_class_init:
 **/
static void
gpm_brightness_class_init (GpmBrightnessClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS (klass);
	object_class->finalize = gpm_brightness_finalize;
	object_class->get_property = gpm_brightness_get_property;

	g_object_class_install_property (object_class, PROP_MONITOR_REACHABLE,
		g_param_spec_boolean ("monitor-reachable",
				      "Monitor reachable",
				      "Whether the monitor still answers DDC/CI",
				      TRUE,
				      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS));

	signals [BRIGHTNESS_CHANGED] =
		g_signal_new ("brightness-changed",
			      G_TYPE_FROM_CLASS (object_class), G_SIGNAL_RUN_LAST,
			      G_STRUCT_OFFSET (GpmBrightnessClass, brightness_changed),
			      NULL, NULL, g_cclosure_marshal_VOID__UINT,
			      G_TYPE_NONE, 1, G_TYPE_UINT);
}

/**
 * gpm_brightness_init:
 * @brightness: This brightness class instance
 **/
/* The preference changed in the applet: re-evaluate which backend to use
 * without restarting the daemon. */
#ifdef HAVE_X11
/* Wire the RandR side: the screen-resource cache, the root window, the event
 * filter and XRRSelectInput.  Needed at start-up AND whenever the backend
 * switches to gamma at runtime.  A daemon that started with the ddc or kernel
 * backend never opens the X display at all - setup_display() returns before
 * priv->dpy is set - so switching to gamma later left root_window NULL and
 * every ramp write silently returned FALSE. */
static void
gpm_brightness_setup_x11 (GpmBrightness *brightness)
{
	GdkScreen *screen;
	GdkDisplay *display;
	int event_base;
	int ignore;

	if (brightness->priv->dpy == NULL || brightness->priv->root_window != NULL)
		return;

	brightness->priv->resources = g_ptr_array_new_with_free_func ((GDestroyNotify) XRRFreeScreenResources);

	screen = gdk_screen_get_default ();
	brightness->priv->root_window = gdk_screen_get_root_window (screen);
	display = gdk_display_get_default ();

	/* as we a filtering by a window, we have to add an event type */
	if (!XRRQueryExtension (GDK_DISPLAY_XDISPLAY (gdk_display_get_default()), &event_base, &ignore)) {
		g_warning ("can't get event_base for XRR");
		event_base = 0;
	}
	brightness->priv->rr_event_base = event_base;
	gdk_x11_register_standard_event_type (display, event_base, RRNotify + 1);
	gdk_window_add_filter (brightness->priv->root_window,
			       gpm_brightness_filter_xevents, brightness);

	/* don't abort on error */
	gdk_x11_display_error_trap_push (display);
	XRRSelectInput (GDK_DISPLAY_XDISPLAY (gdk_display_get_default()),
			GDK_WINDOW_XID (brightness->priv->root_window),
			RRScreenChangeNotifyMask |
			RROutputPropertyNotifyMask);
	gdk_display_flush (display);
	if (gdk_x11_display_error_trap_pop (display))
		g_warning ("failed to select XRRSelectInput");

	/* create cache of XRRScreenResources as XRRGetScreenResources() is slow */
	gpm_brightness_update_cache (brightness);
}
#endif

static void
gpm_brightness_backend_changed (GSettings *settings, const gchar *key,
				GpmBrightness *brightness)
{
	g_free (brightness->priv->backend);
	brightness->priv->backend = g_settings_get_string (settings, key);
	g_debug ("Brightness backend changed to %s", brightness->priv->backend);

	/* Release the OLD backend first.  Resetting only the new one leaves the
	 * previous mechanism at its dimmed value: switching DDC -> gamma kept the
	 * panel's backlight at 0 while the ramp went to 1.0, so the screen stayed
	 * black and nothing could be explained by the UI. */
#ifdef HAVE_DDCUTIL
	if (brightness->priv->use_ddc && brightness->priv->ddc_thread != NULL) {
		/* libddcutil ties the display handle to the thread that opened it,
		 * so the reset has to be done BY the worker.  Post a full-range
		 * write and let gpm_brightness_ddc_stop() drain it. */
		g_mutex_lock (&brightness->priv->ddc_lock);
		brightness->priv->ddc_target = 100;
		brightness->priv->ddc_has_work = TRUE;
		g_cond_signal (&brightness->priv->ddc_cond);
		g_mutex_unlock (&brightness->priv->ddc_lock);
	}

	/* Stop the worker even when the new backend is not DDC.  The flag was
	 * cleared a few lines below, so gpm_brightness_start_ddc() - the only
	 * place that used to call ddc_stop() - is never reached on a ddc ->
	 * gamma or ddc -> kernel switch: the old thread kept its handle, kept
	 * re-asserting the old percentage over I2C and fought the new backend,
	 * and switching back later spawned a second worker whose flock failed. */
	gpm_brightness_ddc_stop (brightness);
#endif
	if (brightness->priv->use_gamma)
		gpm_brightness_gamma_apply (brightness, 1.0);

	brightness->priv->use_gamma = FALSE;
	brightness->priv->use_ddc = FALSE;
	brightness->priv->has_extension = gpm_brightness_setup_display (brightness);
#ifdef HAVE_X11
	/* Coming from ddc/kernel the X display was never opened: wire it now,
	 * otherwise the ramp write has no root window. */
	if (brightness->priv->use_gamma)
		gpm_brightness_setup_x11 (brightness);
#endif

	/* Then start the new backend from a known state. */
	brightness->priv->cache_trusted = FALSE;
	brightness->priv->shared_value = 100;
	gpm_brightness_set (brightness, 100, NULL);
}

/* The idle and the delay exist for the same reason: ddca_init() starts
 * libddcutil's "sleep_watch_thr", which takes the shared libdbus system
 * connection to watch logind.  mate-power-manager requests
 * org.freedesktop.Policy.Power on that bus with a blocking
 * send_with_reply_and_block right after creating the manager, so running
 * ddca_init() during startup parks the main thread in dbus_bus_request_name
 * until the 25 s timeout - measured with gdb, both threads inside libdbus, and
 * the daemon answering no D-Bus method for the whole window.  After the main
 * loop is up there is nothing left to collide with. */
#ifdef HAVE_DDCUTIL
static gboolean
ddc_warmup_idle_cb (gpointer data)
{
	GThread *warm;

	(void) data;

	warm = g_thread_new ("ddc-warmup", gpm_brightness_ddc_warmup, NULL);
	g_thread_unref (warm);
	return G_SOURCE_REMOVE;
}
#endif

static void
gpm_brightness_init (GpmBrightness *brightness)
{
	brightness->priv = gpm_brightness_get_instance_private (brightness);

	brightness->priv->cache_trusted = FALSE;
	brightness->priv->has_changed_events = FALSE;
	brightness->priv->ddc_reachable = TRUE;
	brightness->priv->cache_percentage = 0;
	brightness->priv->hw_changed = FALSE;
	brightness->priv->extension_levels = -1;

	brightness->priv->settings = g_settings_new ("org.mate.power-manager");
	brightness->priv->backend =
		g_settings_get_string (brightness->priv->settings,
				       "brightness-backend");
	g_debug ("Brightness backend preference: %s", brightness->priv->backend);

#ifdef HAVE_DDCUTIL
	/* Warm libddcutil up in the background so switching to the ddc backend
	 * is immediate instead of waiting for init + bus scan - but ONLY when the
	 * ddc backend can actually be in use.  ddca_init() probes every i2c bus,
	 * and on a monitor that does not answer DDC/CI that scan does not finish
	 * for minutes; meanwhile it holds ddc_init_lock, so every brightness call
	 * queues behind it and the daemon stops answering D-Bus altogether
	 * (measured: the panel froze ~100 s at login because the applet's
	 * synchronous call waited on a daemon that would never reply).  A gamma or
	 * kernel session pays nothing for this by never starting the scan. */
	if (g_strcmp0 (brightness->priv->backend, "ddc") == 0 ||
	    g_strcmp0 (brightness->priv->backend, "auto") == 0)
		g_timeout_add (1500, ddc_warmup_idle_cb, NULL);
#endif

	g_signal_connect (brightness->priv->settings,
			  "changed::brightness-backend",
			  G_CALLBACK (gpm_brightness_backend_changed),
			  brightness);

	/* Wayland session (or no X at all): RandR is unavailable, but DDC/CI and
	 * the kernel backlight do not need it - set the backend up here, since the
	 * X11 block below is skipped entirely. */
	if (gdk_display_get_default () == NULL ||
	    !GDK_IS_X11_DISPLAY (gdk_display_get_default ())) {
		brightness->priv->has_extension =
			gpm_brightness_setup_display (brightness);
		if (!brightness->priv->has_extension)
			g_debug ("no dimming backend available on this display server");
	}

#ifdef HAVE_X11
	/* On X11 the backend is chosen here: setup_display() fills priv->dpy on
	 * the RandR path and returns early for the ddc and kernel backends.  Gate
	 * the RandR wiring on dpy AFTER that call, never before it: dpy is NULL
	 * until setup_display() runs, so testing it first skipped the call
	 * entirely and left the daemon with no backend at all ("Dim capable
	 * hardware not present" with the applet showing a red cross). */
	if (gdk_display_get_default () != NULL &&
	    GDK_IS_X11_DISPLAY (gdk_display_get_default ())) {
		brightness->priv->has_extension = gpm_brightness_setup_display (brightness);
		if (brightness->priv->has_extension == FALSE)
			g_debug ("no XRANDR extension");

		/* ddc/kernel: no RandR wiring, and priv->dpy is legitimately NULL. */
		if (brightness->priv->dpy == NULL)
			return;

		gpm_brightness_setup_x11 (brightness);
		return;
	}
#endif
	g_debug ("No XRandR brightness backend; using sysfs fallback only");
}

/**
 * gpm_brightness_new:
 * Return value: A new brightness class instance.
 * Can return NULL if no suitable hardware is found.
 **/
GpmBrightness *
gpm_brightness_new (void)
{
	if (gpm_brightness_object != NULL) {
		g_object_ref (gpm_brightness_object);
	} else {
		gpm_brightness_object = g_object_new (GPM_TYPE_BRIGHTNESS, NULL);
		g_object_add_weak_pointer (gpm_brightness_object, &gpm_brightness_object);
	}
	return GPM_BRIGHTNESS (gpm_brightness_object);
}
