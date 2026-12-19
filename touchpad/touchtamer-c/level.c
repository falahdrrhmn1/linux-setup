/* Brightness (logind D-Bus) and volume (libpulse) level controller. */
#include "level.h"

#include <dirent.h>
#include <gio/gio.h>
#include <math.h>
#include <pulse/glib-mainloop.h>
#include <pulse/pulseaudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Level {
    const Config *cfg;
    LevelCallback cb;
    void *user;

    char backlight_dir[512];
    char backlight_name[128];
    int max_brightness;

    double acc[2];
    double level[2];
    bool has_level[2];
    double last_apply;
    int last_pct[2];

    bool sysbus_tried;
    GDBusConnection *sysbus;

    pa_glib_mainloop *pml;
    pa_mainloop_api *papi;
    pa_context *pctx;
    bool pulse_ready;
    char default_sink[256];
    int sink_channels;
    double cached_vol;
    bool have_vol;
    bool muted;
    guint pulse_retry;
};

static int cmp_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static void find_backlight(Level *l)
{
    l->backlight_dir[0] = '\0';
    l->backlight_name[0] = '\0';
    l->max_brightness = 0;

    DIR *d = opendir("/sys/class/backlight");
    if (!d)
        return;

    char names[32][64];
    int count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        if (count < 32)
            snprintf(names[count++], 64, "%.63s", de->d_name);
    }
    closedir(d);
    if (count == 0)
        return;

    qsort(names, (size_t)count, sizeof(names[0]), cmp_str);
    const char *pick = names[0];
    for (int i = 0; i < count; i++) {
        if (strcmp(names[i], "intel_backlight") == 0) {
            pick = names[i];
            break;
        }
    }

    snprintf(l->backlight_dir, sizeof(l->backlight_dir),
             "/sys/class/backlight/%.63s", pick);
    snprintf(l->backlight_name, sizeof(l->backlight_name), "%.127s", pick);

    char path[1024];
    snprintf(path, sizeof(path), "%s/max_brightness", l->backlight_dir);
    FILE *fh = fopen(path, "r");
    if (!fh)
        return;
    int v = 0;
    if (fscanf(fh, "%d", &v) == 1)
        l->max_brightness = v;
    fclose(fh);
}

static int read_brightness(Level *l)
{
    if (!l->backlight_dir[0])
        return 50;
    char path[1024];
    snprintf(path, sizeof(path), "%s/brightness", l->backlight_dir);
    FILE *fh = fopen(path, "r");
    if (!fh)
        return 50;
    int cur = 0;
    int ok = fscanf(fh, "%d", &cur);
    fclose(fh);
    if (ok != 1)
        return 50;
    if (l->max_brightness > 0)
        return (int)lround(cur * 100.0 / l->max_brightness);
    return 50;
}

static bool set_brightness(Level *l, int pct)
{
    if (!l->backlight_dir[0] || l->max_brightness <= 0)
        return false;

    /* 0 really is off, like the Fn keys: those and the gesture bring it back */
    int clamped = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    long value = lround(clamped * l->max_brightness / 100.0);

    if (!l->sysbus_tried) {
        l->sysbus_tried = true;
        GError *err = NULL;
        l->sysbus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
        if (!l->sysbus && err)
            g_error_free(err);
    }
    if (l->sysbus) {
        GVariant *params = g_variant_new("(ssu)", "backlight", l->backlight_name,
                                         (guint32)value);
        /* no reply needed: waiting here would make dragging stutter */
        g_dbus_connection_call(
            l->sysbus, "org.freedesktop.login1",
            "/org/freedesktop/login1/session/auto",
            "org.freedesktop.login1.Session", "SetBrightness", params, NULL,
            G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
    }
    return true;
}

/* ---------- PulseAudio ---------- */

static gboolean pulse_retry_cb(gpointer u);
static void server_info_cb(pa_context *c, const pa_server_info *info, void *u);
static void sink_info_cb(pa_context *c, const pa_sink_info *info, int eol,
                         void *u);

static void sub_cb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx,
                   void *u)
{
    (void)idx;
    Level *l = u;
    int facility = t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
    if (facility == PA_SUBSCRIPTION_EVENT_SERVER ||
        facility == PA_SUBSCRIPTION_EVENT_SINK)
        pa_context_get_server_info(c, server_info_cb, l);
}

static void ctx_state_cb(pa_context *c, void *u)
{
    Level *l = u;
    pa_context_state_t st = pa_context_get_state(c);
    if (st == PA_CONTEXT_READY) {
        if (!l->pulse_ready) {
            l->pulse_ready = true;
            pa_context_set_subscribe_callback(c, sub_cb, l);
            pa_context_subscribe(c,
                                 PA_SUBSCRIPTION_MASK_SINK |
                                     PA_SUBSCRIPTION_MASK_SERVER,
                                 NULL, NULL);
            pa_context_get_server_info(c, server_info_cb, l);
        }
    } else if (!PA_CONTEXT_IS_GOOD(st)) {
        l->pulse_ready = false;
        if (!l->pulse_retry)
            l->pulse_retry = g_timeout_add_seconds(3, pulse_retry_cb, l);
    }
}

static void server_info_cb(pa_context *c, const pa_server_info *info, void *u)
{
    Level *l = u;
    if (!info)
        return;
    if (info->default_sink_name) {
        snprintf(l->default_sink, sizeof(l->default_sink), "%s",
                 info->default_sink_name);
        pa_context_get_sink_info_by_name(c, l->default_sink, sink_info_cb, l);
    }
}

static void sink_info_cb(pa_context *c, const pa_sink_info *info, int eol,
                         void *u)
{
    (void)c;
    Level *l = u;
    if (eol < 0)
        return;
    if (eol > 0 || !info)
        return;
    l->sink_channels = (int)info->volume.channels;
    if (l->sink_channels > 0) {
        l->cached_vol =
            100.0 * (double)info->volume.values[0] / (double)PA_VOLUME_NORM;
        l->have_vol = true;
        l->muted = info->mute != 0;
    }
}

static void pulse_connect(Level *l);

/* PulseAudio restarted: drop the dead context outside its own callback. */
static gboolean pulse_retry_cb(gpointer u)
{
    Level *l = u;
    l->pulse_retry = 0;
    if (l->pctx) {
        pa_context_set_state_callback(l->pctx, NULL, NULL);
        pa_context_disconnect(l->pctx);
        pa_context_unref(l->pctx);
        l->pctx = NULL;
    }
    pulse_connect(l);
    return G_SOURCE_REMOVE;
}

static void pulse_init(Level *l)
{
    l->pml = pa_glib_mainloop_new(NULL);
    if (!l->pml)
        return;
    l->papi = pa_glib_mainloop_get_api(l->pml);
    pulse_connect(l);
}

static void pulse_connect(Level *l)
{
    l->pctx = pa_context_new(l->papi, "touchtamer");
    if (!l->pctx)
        return;
    pa_context_set_state_callback(l->pctx, ctx_state_cb, l);
    pa_context_connect(l->pctx, NULL, PA_CONTEXT_NOFLAGS, NULL);
}

static int read_volume(Level *l)
{
    if (l->have_vol)
        return (int)lround(l->cached_vol);
    return 50;
}

static void op_done(pa_operation *o)
{
    if (o)
        pa_operation_unref(o);
}

static bool set_volume(Level *l, int pct)
{
    if (l->pctx && l->pulse_ready && l->default_sink[0]) {
        unsigned int ch =
            l->sink_channels > 0 ? (unsigned int)l->sink_channels : 2u;
        if (ch > PA_CHANNELS_MAX)
            ch = PA_CHANNELS_MAX;
        pa_cvolume cv;
        pa_cvolume_init(&cv);
        pa_volume_t v = (pa_volume_t)((double)pct *
                                      (double)PA_VOLUME_NORM / 100.0);
        pa_cvolume_set(&cv, ch, v);
        op_done(pa_context_set_sink_volume_by_name(l->pctx, l->default_sink, &cv, NULL,
                                           NULL));
        l->cached_vol = pct;
        if (l->muted && pct > 0) {        /* turning it up means: I want sound */
            op_done(pa_context_set_sink_mute_by_name(l->pctx, l->default_sink, 0,
                                                     NULL, NULL));
            l->muted = false;
        }
    }
    return true;
}

/* ---------- controller ---------- */

Level *level_new(const Config *cfg, LevelCallback cb, void *user)
{
    Level *l = calloc(1, sizeof(*l));
    if (!l)
        return NULL;
    l->cfg = cfg;
    l->cb = cb;
    l->user = user;
    l->last_pct[0] = -1;
    l->last_pct[1] = -1;
    find_backlight(l);
    pulse_init(l);
    return l;
}

int level_get(Level *l, int target, bool *muted)
{
    *muted = target == 2 && l->muted;
    return target == 1 ? read_brightness(l) : read_volume(l);
}

void level_set(Level *l, int target, int pct)
{
    if (target == 1)
        set_brightness(l, pct);
    else if (pct >= 0)
        set_volume(l, pct);
    else if (l->pctx && l->pulse_ready && l->default_sink[0]) {
        l->muted = !l->muted;
        op_done(pa_context_set_sink_mute_by_name(l->pctx, l->default_sink, l->muted,
                                                 NULL, NULL));
    }
}

static int read_level(Level *l, int target)
{
    if (target == 1)
        return read_brightness(l);
    return read_volume(l);
}

void level_begin(Level *l, int target)
{
    int idx = target - 1;
    if (idx < 0 || idx > 1)
        return;
    l->level[idx] = (double)read_level(l, target);
    l->has_level[idx] = true;
    l->last_pct[idx] = -1;
}

void level_add(Level *l, int target, double pct)
{
    int idx = target - 1;
    if (idx < 0 || idx > 1)
        return;
    l->acc[idx] += pct;
}

void level_flush(Level *l, bool force)
{
    double now = tt_now();
    if (!force && now - l->last_apply < 0.03)
        return;
    l->last_apply = now;

    for (int idx = 0; idx < 2; idx++) {
        double change = l->acc[idx];
        if (change == 0.0)
            continue;
        l->acc[idx] = 0.0;
        if (!l->has_level[idx]) {
            l->level[idx] = (double)read_level(l, idx + 1);
            l->has_level[idx] = true;
        }
        double lv = l->level[idx] + change;
        lv = tt_clampd(lv, 0.0, 100.0);
        l->level[idx] = lv;
        int pct = (int)(lv + 0.5);
        if (pct == l->last_pct[idx])
            continue;
        l->last_pct[idx] = pct;
        if (idx == 0) {
            if (set_brightness(l, pct)) {
                tt_log(l->cfg, "apply brightness -> %d%%", pct);
                if (l->cb)
                    l->cb(1, pct, l->user);
            }
        } else {
            if (set_volume(l, pct)) {
                tt_log(l->cfg, "apply volume -> %d%%", pct);
                if (l->cb)
                    l->cb(2, pct, l->user);
            }
        }
    }
}

void level_free(Level *l)
{
    if (!l)
        return;
    if (l->pulse_retry)
        g_source_remove(l->pulse_retry);
    if (l->pctx) {
        pa_context_set_state_callback(l->pctx, NULL, NULL);
        pa_context_disconnect(l->pctx);
        pa_context_unref(l->pctx);
    }
    if (l->pml)
        pa_glib_mainloop_free(l->pml);
    if (l->sysbus)
        g_object_unref(l->sysbus);
    free(l);
}
