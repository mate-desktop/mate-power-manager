AC_PREREQ(2.63)

AC_INIT([mate-power-manager], [1.29.1], [https://github.com/mate-desktop/mate-power-manager/pulls],
        [mate-power-manager], [https://mate-desktop.org])
AC_CONFIG_SRCDIR(src)
AM_INIT_AUTOMAKE([1.9 no-dist-gzip dist-xz check-news tar-ustar])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_MACRO_DIRS([m4])

# enable nice build output on automake1.11
m4_ifdef([AM_SILENT_RULES],[AM_SILENT_RULES([yes])])

MATE_DEBUG_CHECK([no])
MATE_COMPILE_WARNINGS

AC_PROG_CC
AM_PROG_CC_C_O

AC_PROG_INSTALL
LT_INIT

YELP_HELP_INIT

AC_PATH_PROG(GLIB_GENMARSHAL, glib-genmarshal)

# GLIB_COMPILE_RESOURCES
AC_ARG_VAR([GLIB_COMPILE_RESOURCES],[glib-compile-resources bin])
AC_PATH_PROG([GLIB_COMPILE_RESOURCES],[glib-compile-resources],[])
if test -z "$GLIB_COMPILE_RESOURCES"; then
	AC_MSG_ERROR([glib-compile-resources not found])
fi

# XMLLINT
AC_ARG_VAR([XMLLINT],[xmllint bin])
AC_PATH_PROG([XMLLINT],[xmllint],[])
if test -z "$XMLLINT"; then
	AC_MSG_ERROR([xmllint not found])
fi

AC_ARG_ENABLE(deprecated,
        [AS_HELP_STRING([--enable-deprecated],
                [Warn about deprecated usages [default=no]])],,
         [enable_deprecated=no])

if test "x$enable_deprecated" = "xyes"; then
	DISABLE_DEPRECATED=""
	CPPFLAGS="$CPPFLAGS $DISABLE_DEPRECATED"
fi

CPPFLAGS="$CPPFLAGS -fexceptions"

dnl ---------------------------------------------------------------------------
dnl - gettext stuff
dnl ---------------------------------------------------------------------------
AM_GNU_GETTEXT_VERSION([0.19.8])
AM_GNU_GETTEXT_REQUIRE_VERSION([0.19.8])
AM_GNU_GETTEXT([external])

GETTEXT_PACKAGE=AC_PACKAGE_NAME
AC_SUBST(GETTEXT_PACKAGE)
AC_DEFINE(GETTEXT_PACKAGE, "AC_PACKAGE_NAME", [foo])

GLIB_GSETTINGS

dnl ----------------------------------------------------------------------------
dnl - Library dependencies
dnl ----------------------------------------------------------------------------
GLIB_REQUIRED=2.50.0
GIO_REQUIRED=2.50.0
GDK_REQUIRED=3.22.0
GTK_REQUIRED=3.22.0
LIBSECRET_REQUIRED=0.11
GNOME_KEYRING_REQUIRED=3.0.0
DBUS_REQUIRED=1.0
DBUS_GLIB_REQUIRED=0.70
LIBNOTIFY_REQUIRED=0.7.0
CAIRO_REQUIRED=1.0.0
MATE_DESKTOP_REQUIRED=1.27.1
LIBPANEL_REQUIRED=1.17.0
XRANDR_REQUIRED=1.3.0
XPROTO_REQUIRED=7.0.15
CANBERRA_REQUIRED=0.10
UPOWER_REQUIRED=0.99.8

dnl ---------------------------------------------------------------------------
dnl - Check library dependencies
dnl ---------------------------------------------------------------------------
PKG_CHECK_MODULES(GLIB, glib-2.0 >= $GLIB_REQUIRED gobject-2.0 gio-2.0 >= $GIO_REQUIRED gio-unix-2.0)

PKG_CHECK_MODULES(CANBERRA, libcanberra-gtk3 >= $CANBERRA_REQUIRED)

PKG_CHECK_MODULES(DBUS,[
 dbus-glib-1 >= $DBUS_GLIB_REQUIRED
 dbus-1 >= $DBUS_REQUIRED
 gthread-2.0])

PKG_CHECK_MODULES(CAIRO, [
 gtk+-3.0 >= $GTK_REQUIRED
 cairo >= $CAIRO_REQUIRED])

PKG_CHECK_MODULES(GDK, [
 gdk-3.0 >= $GDK_REQUIRED
 gdk-x11-3.0 >= $GDK_REQUIRED])

PKG_CHECK_MODULES(MATE_DESKTOP, [
 mate-desktop-2.0 >= $MATE_DESKTOP_REQUIRED])

PKG_CHECK_MODULES(X11, [
 xrandr >= $XRANDR_REQUIRED
 x11 xext xproto >= $XPROTO_REQUIRED])
AC_DEFINE([HAVE_X11], 1, [Define if X11 support is available])

# DDC/CI: real monitor brightness on desktops, where there is no backlight
# property.  Optional - without libddcutil the gamma ramp is used instead.
AC_ARG_ENABLE(ddcutil,
	AS_HELP_STRING([--disable-ddcutil],
		[disable DDC/CI monitor brightness (libddcutil)]),
	[], [enable_ddcutil=auto])

AS_IF([test "x$enable_ddcutil" != "xno"], [
PKG_CHECK_MODULES(DDCUTIL, [ddcutil >= 2.0.0], [
	AC_DEFINE([HAVE_DDCUTIL], 1, [Define if DDC/CI support is available])
	have_ddcutil=yes
	dnl ddca_set_non_table_vcp_value2() - the call that skips the read-back -
	dnl only exists since libddcutil 2.2.6.  With an older library use the
	dnl deprecated call and switch verification off instead; both are
	dnl equivalent, since a setting of the VCP value is all this driver can do.
	save_CFLAGS="$CFLAGS"
	save_LIBS="$LIBS"
	CFLAGS="$CFLAGS $DDCUTIL_CFLAGS"
	LIBS="$LIBS $DDCUTIL_LIBS"
	AC_LINK_IFELSE([AC_LANG_PROGRAM([[
#include <ddcutil_c_api.h>
]], [[
	void *p = (void *) ddca_set_non_table_vcp_value2;
	(void) p;
]])], [
		AC_DEFINE([HAVE_DDCUTIL_SET_VCP_VALUE2], 1,
			  [Define if libddcutil has ddca_set_non_table_vcp_value2()])
	], [
		AC_MSG_WARN([libddcutil without ddca_set_non_table_vcp_value2(), using the verifying call with verification disabled])
	])
	CFLAGS="$save_CFLAGS"
	LIBS="$save_LIBS"
], [
	if test "x$enable_ddcutil" = "xyes"; then
		AC_MSG_ERROR([DDC/CI support was requested but libddcutil >= 2.0.0 was not found])
	fi
	have_ddcutil=no
])
])
AC_SUBST(DDCUTIL_CFLAGS)
AC_SUBST(DDCUTIL_LIBS)

PKG_CHECK_MODULES(LIBNOTIFY, libnotify >= $LIBNOTIFY_REQUIRED)

PKG_CHECK_MODULES(UPOWER, upower-glib >= $UPOWER_REQUIRED)

dnl ---------------------------------------------------------------------------
dnl - Build with appindicator support
dnl ---------------------------------------------------------------------------
AC_ARG_ENABLE(appindicator,
        AS_HELP_STRING([--enable-appindicator],
                        [Enable ayatana appindicator support (default: auto)]),
        [enable_appindicator=$enableval],
        [enable_appindicator=auto])

AC_MSG_CHECKING([whether to support appindicator])

have_appindicator=no
if test "x$enable_appindicator" != "xno"; then
        PKG_CHECK_MODULES(APPLICATION_INDICATOR, ayatana-appindicator3-0.1, [
                have_appindicator=yes
                AC_DEFINE([HAVE_APP_INDICATOR], 1, [Define if appindicator support is enabled])
        ], [
                if test "x$enable_appindicator" = "xyes"; then
                        AC_MSG_ERROR([appindicator support requested but ayatana-appindicator3-0.1 not found])
                fi
        ])
fi

if test "x$have_appindicator" = "xyes"; then
        AC_MSG_RESULT([yes])
else
        AC_MSG_RESULT([no])
fi

dnl ---------------------------------------------------------------------------
dnl - Make paths available for source files
dnl ---------------------------------------------------------------------------
AC_SUBST(SYSCONFDIR, $sysconfdir)
AC_SUBST(DATADIR, $datadir)
AC_SUBST(BINDIR, $bindir)
AC_SUBST(SBINDIR, $sbindir)

dnl ---------------------------------------------------------------------------
dnl - Build with Wayland support
dnl ---------------------------------------------------------------------------
AC_ARG_ENABLE(wayland,
        AS_HELP_STRING([--enable-wayland],
                        [Enable Wayland support (default: auto)]),
        [enable_wayland=$enableval],
        [enable_wayland=auto])

AC_MSG_CHECKING([whether to support Wayland])

have_wayland=no
if test "x$enable_wayland" != "xno"; then
        PKG_CHECK_MODULES(WAYLAND_CLIENT, wayland-client, [
                have_wayland=yes
        ], [
                if test "x$enable_wayland" = "xyes"; then
                        AC_MSG_ERROR([Wayland support requested but wayland-client not found])
                fi
        ])

        if test "x$have_wayland" = "xyes"; then
                PKG_CHECK_MODULES(WAYLAND_PROTOCOLS, wayland-protocols, [], [
                        if test "x$enable_wayland" = "xyes"; then
                                AC_MSG_ERROR([Wayland support requested but wayland-protocols not found])
                        fi
                        have_wayland=no
                ])

                if test "x$have_wayland" = "xyes"; then
                        WAYLAND_PROTOCOLS_DATADIR=`pkg-config --variable=pkgdatadir wayland-protocols`
                        AC_SUBST(WAYLAND_PROTOCOLS_DATADIR)
                        AC_PATH_PROG([WAYLAND_SCANNER], [wayland-scanner], [no])
                        if test "x$WAYLAND_SCANNER" = "xno"; then
                                if test "x$enable_wayland" = "xyes"; then
                                        AC_MSG_ERROR([Wayland support requested but wayland-scanner not found])
                                fi
                                have_wayland=no
                        fi
                fi

                if test "x$have_wayland" = "xyes"; then
                        AC_MSG_CHECKING([for wlr-output-power-management-unstable-v1.xml])
                        WLR_PROTOCOLS_XML="${srcdir}/src/wlr-output-power-management-unstable-v1.xml"
                        if test ! -f "$WLR_PROTOCOLS_XML"; then
                                AC_MSG_RESULT([not found])
                                AC_MSG_ERROR([wlr-output-power-management-unstable-v1.xml not found in src/.])
                        fi
                        AC_MSG_RESULT([yes])
                fi

                if test "x$have_wayland" = "xyes"; then
                        PKG_CHECK_MODULES(GTK_LAYER_SHELL, gtk-layer-shell-0, [], [
                                if test "x$enable_wayland" = "xyes"; then
                                        AC_MSG_ERROR([Wayland support requested but gtk-layer-shell not found])
                                fi
                                have_wayland=no
                        ])
                fi
        fi
fi

if test "x$have_wayland" = "xyes"; then
        AC_DEFINE([HAVE_WAYLAND], 1, [Define if Wayland support is enabled])
        AC_MSG_RESULT([yes])
else
        AC_MSG_RESULT([no])
fi

AM_CONDITIONAL([HAVE_WAYLAND], [test "x$have_wayland" = "xyes"])

dnl ---------------------------------------------------------------------------
dnl - Build self tests
dnl ---------------------------------------------------------------------------
AC_ARG_ENABLE(tests,
              AS_HELP_STRING([--enable-tests],
                             [Build self tests]),
              enable_tests=$enableval,enable_tests=no)

AC_MSG_CHECKING([whether to support tests])
have_tests=no
if test x$enable_tests = xyes ; then
    have_tests=yes
    AC_DEFINE(HAVE_TESTS, 1, [Define if we want to use the self tests])
    AC_MSG_RESULT(yes)
else
    AC_MSG_RESULT(no)
fi
AM_CONDITIONAL([HAVE_TESTS], [test $have_tests = yes])

dnl ---------------------------------------------------------------------------
dnl - Build libsecret support
dnl ---------------------------------------------------------------------------
AC_ARG_WITH(libsecret,
        [AS_HELP_STRING([--without-libsecret],
                        [Disable the use of libsecret])],
        [],
        [with_libsecret=yes])

AM_CONDITIONAL([WITH_LIBSECRET],[test "$with_libsecret" = "yes"])

if test "$with_libsecret" = "yes"; then
        PKG_CHECK_MODULES(LIBSECRET, libsecret-1 >= $LIBSECRET_REQUIRED)
        AC_DEFINE([WITH_LIBSECRET],[1],[Define if LIBSECRET support is enabled])
fi

dnl ---------------------------------------------------------------------------
dnl - Build gnome-keyring support
dnl ---------------------------------------------------------------------------
AC_ARG_WITH(keyring,
        [AS_HELP_STRING([--with-keyring],
                        [Enable the use of gnome-keyring])],
        [],
        [with_keyring=no])

AM_CONDITIONAL([WITH_KEYRING],[test "$with_keyring" = "yes"])

if test "$with_keyring" = "yes"; then
        PKG_CHECK_MODULES(KEYRING, gnome-keyring-1 >= $GNOME_KEYRING_REQUIRED)
        AC_DEFINE([WITH_KEYRING],[1],[Define if KEYRING support is enabled])
fi

if test "$with_libsecret" = "yes" -a "$with_keyring" = "yes"; then
	AC_MSG_ERROR([Please select only 1, keyring or libsecret])
fi

dnl ---------------------------------------------------------------------------
dnl - Build applets
dnl ---------------------------------------------------------------------------
AC_ARG_ENABLE(applets,
              AS_HELP_STRING([--disable-applets],
                             [Build the extra power applets]),
              enable_applets=$enableval,enable_applets=yes)

AC_MSG_CHECKING([whether to build applet support])
have_applets=no
if test x$enable_applets = xyes ; then
    have_applets=yes

    PKG_CHECK_MODULES(PANEL, [libmatepanelapplet-4.0 >= $LIBPANEL_REQUIRED])
    AC_DEFINE(HAVE_APPLETS, 1, [Define if we are building applets])
fi
AC_MSG_RESULT([$have_applets])
AM_CONDITIONAL([HAVE_APPLETS], [test $have_applets = yes])

AC_ARG_ENABLE(applets-in-process,
              AS_HELP_STRING([--enable-applets-in-process],
                             [Build applets in-process (default: no)]),
              enable_applets_inprocess=$enableval,enable_applets_inprocess=no)

AC_MSG_CHECKING([whether to build applets in-process])
if test x$enable_applets_inprocess = xyes ; then
    AC_DEFINE(APPLETS_INPROCESS, 1, [Define if we are building in-process applets])
    AC_MSG_RESULT(yes)
else
    AC_MSG_RESULT(no)
fi
AM_CONDITIONAL([APPLETS_INPROCESS], [test x$enable_applets_inprocess = xyes])

dnl ---------------------------------------------------------------------------
dnl - Are we specifying a different dbus root ?
dnl ---------------------------------------------------------------------------
AC_ARG_WITH(dbus-services,
            AS_HELP_STRING([--with-dbus-services=<dir>],
                           [where D-BUS services directory is]),
            [DBUS_SERVICES_DIR="$with_dbus_services"],
            [DBUS_SERVICES_DIR="$DATADIR/dbus-1/services"])
AC_SUBST(DBUS_SERVICES_DIR)

dnl ---------------------------------------------------------------------------
dnl - Check for Solaris kstat support
dnl ---------------------------------------------------------------------------
AC_MSG_CHECKING(for Solaris kstat)
AC_CHECK_LIB(kstat, kstat_open,
	     [
	       AC_DEFINE(HAVE_KSTAT, 1, [Define if Solaris kstat is support])
	       GPM_EXTRA_LIBS="$GPM_EXTRA_LIBS -lkstat"
	     ])
AC_SUBST(GPM_EXTRA_LIBS)

dnl ---------------------------------------------------------------------------
dnl - Makefiles, etc.
dnl ---------------------------------------------------------------------------
AC_CONFIG_FILES([
Makefile
src/Makefile
applets/Makefile
applets/brightness/Makefile
applets/inhibit/Makefile
applets/power-profiles/Makefile
help/Makefile
po/Makefile.in
policy/Makefile
data/Makefile
data/mate-power-manager.desktop.in
data/mate-power-preferences.desktop.in
data/mate-power-statistics.desktop.in
data/org.mate.power-manager.gschema.xml
data/icons/Makefile
])

AC_OUTPUT

dnl ==========================================================================
echo "
Configure summary:

    ${PACKAGE_STRING}
    `echo $PACKAGE_STRING | sed "s/./=/g"`

    prefix ......................: ${prefix}
    datadir .....................: ${datadir}
    compiler ....................: ${CC}
    cflags ......................: ${CFLAGS}
    cwarnings ...................: ${WARN_CFLAGS}

    libsecret support ...........: ${with_libsecret}
    gnome-keyring support .......: ${with_keyring}
    Building extra applets ......: ${enable_applets}
    Applets in-process...........: ${enable_applets_inprocess}
    Appindicator support ........: ${have_appindicator}
    Wayland support .............: ${have_wayland}
    Self test support ...........: ${have_tests}
    dbus-1 services dir .........: $DBUS_SERVICES_DIR
"
if [[ "${prefix}" != "/usr" ]] ; then
	echo '
WARNING!!!  MATE Power Manager uses the "pkexec" utility to provide root
permissions necessary for the "mate-power-backlight-helper" executable to run.

A link should be provided from the file
"/usr/share/polkit-1/actions/org.mate.power.policy" to the installed version
"${prefix}/share/polkit-1/actions/org.mate.power.policy" after installation.
'
fi

