/*
 * fpunlock — unlock xfce4-screensaver with a fingerprint *in parallel* with
 * the password prompt.
 *
 * xfce4-screensaver's PAM dialog can only wait for one thing at a time
 * (fingerprint OR password).  So the lock dialog's PAM stack only asks for
 * the password, and this small session daemon waits for a finger at the same
 * time: when fprintd reports a match for the session user, it calls
 * org.xfce.ScreenSaver.SetActive(false) — something every client of the
 * user's session bus may already do, so no new privilege is involved.
 *
 * No polling: everything is D-Bus signals on a GLib main loop.
 * Safety: never grabs input, retries are bounded and delayed, and the reader
 * is released as soon as the screen is unlocked.
 *
 * Build: gcc -O2 -Wall -Wextra -o fpunlock fpunlock.c $(pkg-config --cflags --libs gio-2.0)
 */
#include <gio/gio.h>
#include <glib-unix.h>
#include <stdio.h>
#include <stdarg.h>
#include <pwd.h>
#include <string.h>
#include <unistd.h>

#define FP_BUS      "net.reactivated.Fprint"
#define FP_MANAGER  "/net/reactivated/Fprint/Manager"
#define FP_MGR_IF   "net.reactivated.Fprint.Manager"
#define FP_DEV_IF   "net.reactivated.Fprint.Device"
#define SS_BUS      "org.xfce.ScreenSaver"
#define SS_PATH     "/org/xfce/ScreenSaver"
#define SS_IF       "org.xfce.ScreenSaver"

#define RETRY_MS        800    /* delay before re-trying after an error      */
#define MAX_ERRORS      40     /* give up for this lock after this many      */
#define START_DELAY_MS  400    /* let the lock dialog settle first           */
#define SLOW_RETRY_MS   30000  /* after MAX_ERRORS: keep trying, but rarely   */

/* Wrong fingers: the first FREE_MISSES are retried at once, after that the reader
 * rests longer each time. Never a hard lock-out, and the password always works. */
#define FREE_MISSES     5
#ifndef MISS_DELAY_MS
#define MISS_DELAY_MS   30000
#endif
#define MISS_DELAY_MAX  (MISS_DELAY_MS * 10)

static GDBusConnection *sess, *sys;
static const char *user;
static char *dev_path;          /* claimed device, NULL when not claimed      */
static char *dev_owner;         /* the very fprintd process we talk to        */
static gboolean locked;         /* screensaver active                         */
static gboolean verifying;
static gboolean sleeping;       /* between PrepareForSleep true and false    */
static guint status_sub, retry_id;
static int errors;
static int misses;              /* wrong fingers since the last real unlock   */
static gint64 rest_until;       /* monotonic us: no scan before this          */

static void stop_verify(void);
static void schedule_start(guint ms);

static void logm(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void logm(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "fpunlock: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static GVariant *call_sys(const char *path, const char *iface, const char *method,
                          GVariant *args, const GVariantType *ret, GError **err)
{
    return g_dbus_connection_call_sync(sys, dev_owner ? dev_owner : FP_BUS, path, iface, method, args, ret,
                                       G_DBUS_CALL_FLAGS_NONE, 5000, NULL, err);
}

static void forget_device(void)
{
    g_clear_pointer(&dev_path, g_free);
    g_clear_pointer(&dev_owner, g_free);
    verifying = FALSE;
}

static void unlock_screen(void)
{
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_sync(sess, SS_BUS, SS_PATH, SS_IF, "SetActive",
                                              g_variant_new("(b)", FALSE), NULL,
                                              G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &e);
    if (r)
        g_variant_unref(r);
    else {
        logm("SetActive(false) failed: %s", e->message);
        g_error_free(e);
    }
}

static void on_verify_status(GDBusConnection *c, const char *sender, const char *path,
                             const char *iface, const char *sig, GVariant *p, gpointer d)
{
    const char *result;
    gboolean done;

    (void)c; (void)sender; (void)iface; (void)sig; (void)d;
    if (!dev_path || g_strcmp0(path, dev_path) != 0)
        return;
    g_variant_get(p, "(&sb)", &result, &done);
    logm("status %s done=%d", result, done);

    if (strcmp(result, "verify-match") == 0) {
        stop_verify();
        if (locked)
            unlock_screen();
        return;
    }
    if (!done)
        return;                          /* verify-retry-*: keep waiting      */
    /* verify-no-match / verify-disconnected / verify-unknown-error:
     * restart the scan (fprintd ends the operation after each attempt). */
    if (strcmp(result, "verify-no-match") == 0) {
        misses++;
        if (misses >= FREE_MISSES) {
            guint ms = MISS_DELAY_MS;
            for (int i = FREE_MISSES; i < misses && ms < MISS_DELAY_MAX; i++)
                ms *= 2;
            ms = MIN(ms, (guint)MISS_DELAY_MAX);
            rest_until = g_get_monotonic_time() + (gint64)ms * 1000;
            logm("%d wrong fingers: reader rests for %u s", misses, ms / 1000);
            stop_verify();
            if (locked)
                schedule_start(0);           /* waits until rest_until     */
            return;
        }
        /* keep the claim; just end this scan and start a new one */
        GVariant *r = call_sys(dev_path, FP_DEV_IF, "VerifyStop", NULL, NULL, NULL);
        if (r)
            g_variant_unref(r);
        verifying = FALSE;
        if (locked)
            schedule_start(200);
        return;
    }
    errors++;
    stop_verify();
    if (locked)
        schedule_start(errors < MAX_ERRORS ? RETRY_MS : SLOW_RETRY_MS);
}

static gboolean start_verify(gpointer d)
{
    GError *e = NULL;
    GVariant *r;

    (void)d;
    retry_id = 0;
    if (!locked || verifying || sleeping)
        return G_SOURCE_REMOVE;

    if (!dev_path) {
        r = call_sys(FP_MANAGER, FP_MGR_IF, "GetDefaultDevice", NULL,
                     G_VARIANT_TYPE("(o)"), &e);
        if (!r)
            goto fail;
        g_variant_get(r, "(o)", &dev_path);
        g_variant_unref(r);

        /* From here on address this fprintd process only, not whoever has the name. */
        r = g_dbus_connection_call_sync(sys, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                        "org.freedesktop.DBus", "GetNameOwner",
                                        g_variant_new("(s)", FP_BUS), G_VARIANT_TYPE("(s)"),
                                        G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &e);
        if (!r) {
            forget_device();
            goto fail;
        }
        g_variant_get(r, "(s)", &dev_owner);
        g_variant_unref(r);

        r = call_sys(dev_path, FP_DEV_IF, "Claim", g_variant_new("(s)", user), NULL, &e);
        if (!r) {
            /* Should the claim be a forgotten one of our own, give it back; fprintd
             * refuses this when somebody else holds the reader. */
            GVariant *x = call_sys(dev_path, FP_DEV_IF, "Release", NULL, NULL, NULL);
            if (x)
                g_variant_unref(x);
            forget_device();
            goto fail;
        }
        g_variant_unref(r);
    }

    r = call_sys(dev_path, FP_DEV_IF, "VerifyStart", g_variant_new("(s)", "any"), NULL, &e);
    if (!r)
        goto fail;
    g_variant_unref(r);
    verifying = TRUE;
    logm("waiting for a finger");
    return G_SOURCE_REMOVE;

fail:
    logm("start failed: %s", e ? e->message : "?");
    g_clear_error(&e);
    stop_verify();
    if (locked)
        schedule_start(++errors < MAX_ERRORS ? RETRY_MS : SLOW_RETRY_MS);
    return G_SOURCE_REMOVE;
}

static void schedule_start(guint ms)
{
    if (retry_id)
        g_source_remove(retry_id);
    retry_id = 0;
    if (sleeping)
        return;                          /* on_sleep() starts again         */
    /* also holds after a wake-up or an fprintd restart */
    gint64 rest = (rest_until - g_get_monotonic_time() + 999) / 1000;
    if (rest > (gint64)ms)
        ms = (guint)rest;
    retry_id = g_timeout_add(ms, start_verify, NULL);
}

/* Stop scanning and release the reader (ignoring errors: it may be gone). */
static void stop_verify(void)
{
    GVariant *r;

    if (!dev_path)
        return;
    if (verifying) {
        r = call_sys(dev_path, FP_DEV_IF, "VerifyStop", NULL, NULL, NULL);
        if (r)
            g_variant_unref(r);
        verifying = FALSE;
    }
    r = call_sys(dev_path, FP_DEV_IF, "Release", NULL, NULL, NULL);
    if (r)
        g_variant_unref(r);
    forget_device();
}

static void set_locked(gboolean on)
{
    if (on == locked)
        return;
    locked = on;
    logm("screensaver %s", on ? "active" : "inactive");
    if (on) {
        errors = 0;
        schedule_start(START_DELAY_MS);
    } else {
        misses = 0;                      /* only a real unlock clears these */
        rest_until = 0;
        if (retry_id) {
            g_source_remove(retry_id);
            retry_id = 0;
        }
        stop_verify();
    }
}

static void on_active_changed(GDBusConnection *c, const char *sender, const char *path,
                              const char *iface, const char *sig, GVariant *p, gpointer d)
{
    gboolean v;

    (void)c; (void)sender; (void)path; (void)iface; (void)sig; (void)d;
    g_variant_get(p, "(b)", &v);
    set_locked(v);
}

/* fprintd restarted (e.g. after resume): our claim is gone; start over. */
static void on_fp_owner(GDBusConnection *c, const char *sender, const char *path,
                        const char *iface, const char *sig, GVariant *p, gpointer d)
{
    const char *name, *old, *new_;

    (void)c; (void)sender; (void)path; (void)iface; (void)sig; (void)d;
    g_variant_get(p, "(&s&s&s)", &name, &old, &new_);
    if (strcmp(name, FP_BUS) != 0)
        return;
    /* This signal can be old news: the blocking calls above may already have claimed the
     * reader from the new process by the time it is delivered. Only the exit of the
     * process we really use matters. */
    if (dev_path && g_strcmp0(old, dev_owner) != 0)
        return;
    logm("fprintd %s", *new_ ? "started" : "gone");
    forget_device();
    if (locked && *new_)
        schedule_start(200);
}

/* Leave the reader alone while the system goes to sleep: a call now would start a
 * fresh fprintd that gives up on the sensor for good ("No devices available"). */
static void on_sleep(GDBusConnection *c, const char *sender, const char *path,
                     const char *iface, const char *sig, GVariant *p, gpointer d)
{
    gboolean going;

    (void)c; (void)sender; (void)path; (void)iface; (void)sig; (void)d;
    g_variant_get(p, "(b)", &going);
    logm("%s", going ? "going to sleep" : "awake");
    if (going) {
        stop_verify();
        sleeping = TRUE;
        if (retry_id) {
            g_source_remove(retry_id);
            retry_id = 0;
        }
    } else {
        sleeping = FALSE;
        errors = 0;
        if (locked && !verifying)
            schedule_start(START_DELAY_MS);
    }
}

static void query_initial_state(void)
{
    GVariant *r = g_dbus_connection_call_sync(sess, SS_BUS, SS_PATH, SS_IF, "GetActive",
                                              NULL, G_VARIANT_TYPE("(b)"),
                                              G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000,
                                              NULL, NULL);
    if (r) {
        gboolean v;
        g_variant_get(r, "(b)", &v);
        g_variant_unref(r);
        set_locked(v);
    }
}

static gboolean on_term(gpointer loop)
{
    stop_verify();
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

int main(void)
{
    GError *e = NULL;
    GMainLoop *loop;
    struct passwd *pw = getpwuid(getuid());

    if (!pw) {
        logm("no passwd entry");
        return 1;
    }
    user = g_strdup(pw->pw_name);

    sess = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &e);
    if (!sess) {
        logm("session bus: %s", e->message);
        return 1;
    }
    sys = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &e);
    if (!sys) {
        logm("system bus: %s", e->message);
        return 1;
    }

    /* single instance: own a name on the session bus, exit if taken */
    {
        guint32 rc = 0;
        GVariant *r = g_dbus_connection_call_sync(sess, "org.freedesktop.DBus",
                "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
                g_variant_new("(su)", "io.github.fpunlock", 4u /* DO_NOT_QUEUE */),
                G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
        if (r) {
            g_variant_get(r, "(u)", &rc);
            g_variant_unref(r);
        }
        if (rc != 1 && rc != 4) {
            logm("already running");
            return 0;
        }
    }

    g_dbus_connection_signal_subscribe(sess, NULL, SS_IF, "ActiveChanged", SS_PATH, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, on_active_changed, NULL, NULL);
    status_sub = g_dbus_connection_signal_subscribe(sys, FP_BUS, FP_DEV_IF, "VerifyStatus",
                                                    NULL, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                    on_verify_status, NULL, NULL);
    g_dbus_connection_signal_subscribe(sys, "org.freedesktop.DBus", "org.freedesktop.DBus",
                                       "NameOwnerChanged", "/org/freedesktop/DBus", FP_BUS,
                                       G_DBUS_SIGNAL_FLAGS_NONE, on_fp_owner, NULL, NULL);

    g_dbus_connection_signal_subscribe(sys, "org.freedesktop.login1",
                                       "org.freedesktop.login1.Manager", "PrepareForSleep",
                                       "/org/freedesktop/login1", NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE, on_sleep, NULL, NULL);

    loop = g_main_loop_new(NULL, FALSE);
    g_unix_signal_add(SIGTERM, on_term, loop);
    g_unix_signal_add(SIGINT, on_term, loop);
    query_initial_state();
    g_main_loop_run(loop);
    return 0;
}
