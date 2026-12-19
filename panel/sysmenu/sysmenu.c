/*
 * sysmenu — GNOME/GDM-style system menu for the XFCE panel.
 *
 * Panel button: Wi-Fi, volume and battery indicators.
 * Popup: screenshot / settings / lock / power, volume and brightness sliders,
 *        Wi-Fi (with network list), Bluetooth, Do Not Disturb, Airplane mode.
 *
 * Event driven, no polling while closed:
 *   NetworkManager (libnm), UPower (upower-glib), PulseAudio (libpulse, subscribed),
 *   BlueZ (D-Bus properties), xfconf (Do Not Disturb).
 * Brightness has no change notification in the kernel, so it is read only while
 * the popup is open. It is written through logind (no root helper needed).
 */
#include <math.h>
#include <string.h>

#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <X11/Xatom.h>
#include <libxfce4panel/libxfce4panel.h>
#include <xfconf/xfconf.h>
#include <NetworkManager.h>
#include <upower.h>
#include <glib/gstdio.h>
#include <pulse/pulseaudio.h>
#include <pulse/glib-mainloop.h>
#define WNCK_I_KNOW_THIS_IS_UNSTABLE
#include <libwnck/libwnck.h>

#define POPUP_WIDTH 372
#define BLUR_RADIUS 22
#define POWER_MODE_CONF "/etc/tlp.d/99-mode.conf"   /* written by mode-daya */

typedef struct {
    XfcePanelPlugin *plugin;
    GtkWidget *button;
    GtkWidget *img_dnd, *img_net, *img_vol, *img_mode, *img_bat, *lbl_bat;

    /* popup */
    GtkWidget *popup, *panel;
    GtkWidget *bat_img, *bat_lbl;
    GtkWidget *power_rev, *power_lbl[4];
    int confirm;                      /* index of power item waiting for 2nd click, -1 none */
    GtkWidget *vol_btn_img, *vol_scale;
    GtkWidget *br_row, *br_scale;
    GDBusConnection *bt_conn;
    guint bt_sub, bt_on_id, bt_guard_id;
    int bt_tries;
    GtkWidget *bt_rev, *bt_list, *bt_status;
    guint bt_sig_id, bt_refresh_id, bt_scan_id, bt_agent_id;
    gboolean bt_scanning, bt_want_scan, bt_auditing, bt_audit_again;
    char *bt_busy;                    /* device being paired / connected */
    GtkWidget *t_wifi, *t_bt, *t_dnd, *t_air, *t_mode;
    GtkWidget *wifi_rev, *net_list, *net_status, *pw_box, *user_entry, *pw_entry;
    NMAccessPoint *pending_ap;
    NMActiveConnection *new_ac;       /* login being tried with a typed password */
    NMRemoteConnection *new_conn;
    gulong new_ac_id;
    gboolean updating;
    gint64 vol_user_ts, br_user_ts;
    guint br_timer, br_apply_id, list_refresh_id, clear_status_id;
    int br_pending;
    guint grab_timer, grab_tries;

    /* lifetime guard: plugin_free() marks the App dead, cancels async work and
     * drops the plugin's reference; pending async callbacks keep their own. */
    gboolean dead;
    int refs;
    GCancellable *cancel;

    /* NetworkManager */
    NMClient *nm;
    NMDeviceWifi *wifi;
    NMAccessPoint *ap;
    gulong ap_strength_id;

    /* UPower */
    UpClient *up;
    UpDevice *bat;

    /* PulseAudio */
    pa_glib_mainloop *pml;
    pa_context *pa;
    pa_context *pa_stale;             /* context to unref from an idle */
    guint pa_timer;                   /* reconnect timer, one at a time */
    guint pa_unref_id;
    char *sink;
    pa_cvolume cv;
    int vol;
    gboolean muted;
    gboolean have_sink;

    /* BlueZ */
    GDBusProxy *bt;

    /* xfconf */
    XfconfChannel *notifyd;

    /* power mode (TLP, switched by mode-daya) */
    GFileMonitor *mode_mon;
    gboolean saver;

    /* backlight */
    char *bl_name;
    char *bl_path;
    int bl_max;

    GtkCssProvider *css;

    /* workspaces (Compiz viewports) */
    WnckScreen *screen;
    GtkWidget *ws_dots, *ws_count;
} App;

static void popup_close (App *a);
static void sync_popup (App *a);
static void bt_adapter_changed (App *a);
static void bt_list_stop (App *a);
static void bt_audit (App *a);
static void on_bt_guard (GDBusConnection *c, const char *sender, const char *path, const char *iface,
                         const char *sig, GVariant *par, gpointer ud);
static void update_indicators (App *a);
static void fill_networks (App *a);

/* Each pending async operation holds a reference so the App is not freed until
 * its callback ran (the callback may still receive the App after plugin_free). */
static App *
app_ref (App *a)
{
    a->refs++;
    return a;
}

static void
app_unref (App *a)
{
    if (--a->refs > 0) return;
    g_clear_object (&a->cancel);
    g_free (a);
}

/* ------------------------------------------------------------------ helpers */
static void
spawn (const char *cmd)
{
    GError *err = NULL;
    if (!g_spawn_command_line_async (cmd, &err)) {
        g_warning ("sysmenu: %s: %s", cmd, err->message);
        g_error_free (err);
    }
}

static void set_icon (GtkWidget *img, const char *name);
static void on_mono_style (GtkWidget *img, gpointer ud);

static GtkWidget *
icon (const char *name, int px)
{
    GtkWidget *img = gtk_image_new ();
    gtk_image_set_pixel_size (GTK_IMAGE (img), px);
    set_icon (img, name);
    /* re-colour when the theme / state (e.g. a blue "on" tile) changes */
    g_signal_connect (img, "style-updated", G_CALLBACK (on_mono_style), NULL);
    return img;
}

/* Render an icon as a flat silhouette in the widget's text colour, so the icons
 * stay monochrome (GNOME style) even when the icon theme ships coloured ones. */
static void
render_mono (GtkWidget *img)
{
    const char *name = g_object_get_data (G_OBJECT (img), "icon-name");
    if (!name) return;
    GtkStyleContext *sc = gtk_widget_get_style_context (img);
    GdkRGBA fg;
    gtk_style_context_get_color (sc, gtk_style_context_get_state (sc), &fg);
    int px = gtk_image_get_pixel_size (GTK_IMAGE (img));
    if (px <= 0) px = 16;
    int scale = gtk_widget_get_scale_factor (img);
    GtkIconInfo *info = gtk_icon_theme_lookup_icon_for_scale (gtk_icon_theme_get_default (), name, px, scale,
                                                              GTK_ICON_LOOKUP_FORCE_SIZE | GTK_ICON_LOOKUP_FORCE_SYMBOLIC);
    if (!info) return;
    GdkPixbuf *pb = gtk_icon_info_load_symbolic (info, &fg, NULL, NULL, NULL, NULL, NULL);
    g_object_unref (info);
    if (!pb) return;
    int w = gdk_pixbuf_get_width (pb), h = gdk_pixbuf_get_height (pb);
    cairo_surface_t *out = cairo_image_surface_create (CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create (out);
    cairo_surface_t *src = gdk_cairo_surface_create_from_pixbuf (pb, 1, NULL);
    gdk_cairo_set_source_rgba (cr, &fg);
    cairo_mask_surface (cr, src, 0, 0);
    cairo_destroy (cr);
    cairo_surface_destroy (src);
    cairo_surface_set_device_scale (out, scale, scale);
    gtk_image_set_from_surface (GTK_IMAGE (img), out);
    cairo_surface_destroy (out);
    g_object_unref (pb);
}

static void
set_icon (GtkWidget *img, const char *name)
{
    if (g_strcmp0 (g_object_get_data (G_OBJECT (img), "icon-name"), name) == 0) return;
    g_object_set_data_full (G_OBJECT (img), "icon-name", g_strdup (name), g_free);
    render_mono (img);
}

static void
on_mono_style (GtkWidget *img, gpointer ud)
{
    render_mono (img);
}

static void
add_class (GtkWidget *w, const char *cls)
{
    gtk_style_context_add_class (gtk_widget_get_style_context (w), cls);
}

static void
toggle_class (GtkWidget *w, const char *cls, gboolean on)
{
    GtkStyleContext *c = gtk_widget_get_style_context (w);
    if (on) gtk_style_context_add_class (c, cls);
    else gtk_style_context_remove_class (c, cls);
}

static char *
ssid_of (NMAccessPoint *ap)
{
    GBytes *b = ap ? nm_access_point_get_ssid (ap) : NULL;
    if (!b) return NULL;
    return nm_utils_ssid_to_utf8 (g_bytes_get_data (b, NULL), g_bytes_get_size (b));
}

static const char *
signal_icon (int s)
{
    return s >= 75 ? "network-wireless-signal-excellent-symbolic" :
           s >= 55 ? "network-wireless-signal-good-symbolic" :
           s >= 35 ? "network-wireless-signal-ok-symbolic" :
                     "network-wireless-signal-weak-symbolic";
}

/* Ask Compiz to blur behind a rounded rectangle (boxes approximate the corners). */
static void
set_blur (GtkWidget *w, int x, int y, int width, int height, int r)
{
    GdkWindow *gw = gtk_widget_get_window (w);
    if (!gw || !GDK_IS_X11_WINDOW (gw)) return;
    int in = (int) (r * 0.30);
    long boxes[3][4] = {
        { x + r,  y,       x + width - r,  y + height },
        { x,      y + r,   x + width,      y + height - r },
        { x + in, y + in,  x + width - in, y + height - in },
    };
    long data[2 + 3 * 6];
    data[0] = 4;  /* threshold, as gtk-window-decorator uses */
    data[1] = 0;  /* filter: compiz default */
    for (int i = 0; i < 3; i++) {
        long *d = data + 2 + i * 6;
        d[0] = (1 << 0) | (1 << 2); d[1] = boxes[i][0]; d[2] = boxes[i][1];   /* NORTH|WEST */
        d[3] = (1 << 0) | (1 << 2); d[4] = boxes[i][2]; d[5] = boxes[i][3];
    }
    Display *dpy = GDK_WINDOW_XDISPLAY (gw);
    Atom atom = XInternAtom (dpy, "_COMPIZ_WM_WINDOW_BLUR", False);
    XChangeProperty (dpy, GDK_WINDOW_XID (gw), atom, XA_INTEGER, 32, PropModeReplace,
                     (unsigned char *) data, 2 + 3 * 6);
}

/* ------------------------------------------------------------------ theme */
static const char *CSS_COMMON =
    ".sm-panel { border-radius: 22px; padding: 14px; }"
    ".sm-battery { font-weight: bold; }"
    "image.sm-saver { color: #57e389; }"
    "button.sm-round { min-width: 38px; min-height: 38px; padding: 0; border-radius: 999px;"
    "  border: none; box-shadow: none; background-image: none; }"
    ".sm-tile { border-radius: 999px; min-height: 50px; }"
    ".sm-tile button { background: transparent; border: none; box-shadow: none; background-image: none;"
    "  border-radius: 999px; padding: 0 6px; min-height: 50px; }"
    ".sm-tile button.sm-arrow { min-width: 40px; border-radius: 0 999px 999px 0; }"
    ".sm-tile-title { font-weight: bold; font-size: 10pt; }"
    ".sm-tile-sub { font-size: 8.5pt; }"
    ".sm-list { border-radius: 16px; padding: 6px; }"
    ".sm-list button { background: transparent; border: none; box-shadow: none; background-image: none;"
    "  border-radius: 10px; padding: 6px 8px; }"
    ".sm-list-title { font-weight: bold; padding: 4px 6px; }"
    ".sm-dim { font-size: 9pt; }"
    ".sm-panel scale trough { min-height: 6px; border-radius: 999px; border: none; }"
    ".sm-panel scale highlight { border-radius: 999px; background: #3584e4; border: none; }"
    ".sm-panel scale slider { min-width: 18px; min-height: 18px; border-radius: 999px; background: #ffffff;"
    "  border: none; box-shadow: 0 1px 3px rgba(0,0,0,0.45); }"
    ".sm-panel .sm-tile.on { background: #3584e4; }"
    ".sm-panel .sm-tile.on, .sm-panel .sm-tile.on label, .sm-panel .sm-tile.on image { color: #ffffff; }"
    ".sm-panel .sm-tile.on .sm-arrow { border-left: 1px solid rgba(255,255,255,0.25); }";

static const char *CSS_DARK =
    ".sm-panel { background-color: rgba(24,24,28,0.62); border: 1px solid rgba(255,255,255,0.09); }"
    ".sm-panel, .sm-panel label, .sm-panel image { color: #f2f2f4; }"
    ".sm-dim, .sm-tile-sub { color: rgba(242,242,244,0.70); }"
    "button.sm-round { background-color: rgba(255,255,255,0.10); }"
    "button.sm-round:hover { background-color: rgba(255,255,255,0.18); }"
    ".sm-tile { background-color: rgba(255,255,255,0.10); }"
    ".sm-tile button:hover { background-color: rgba(255,255,255,0.10); }"
    ".sm-tile .sm-arrow { border-left: 1px solid rgba(255,255,255,0.12); }"
    ".sm-list { background-color: rgba(255,255,255,0.06); }"
    ".sm-list button:hover { background-color: rgba(255,255,255,0.10); }"
    ".sm-panel scale trough { background-color: rgba(255,255,255,0.18); }"
    ".sm-danger { color: #ff7b72; }";

static const char *CSS_LIGHT =
    ".sm-panel { background-color: rgba(250,250,252,0.66); border: 1px solid rgba(0,0,0,0.10); }"
    ".sm-panel, .sm-panel label, .sm-panel image { color: #1d1d20; }"
    ".sm-dim, .sm-tile-sub { color: rgba(29,29,32,0.65); }"
    "button.sm-round { background-color: rgba(0,0,0,0.07); }"
    "button.sm-round:hover { background-color: rgba(0,0,0,0.13); }"
    ".sm-tile { background-color: rgba(0,0,0,0.07); }"
    ".sm-tile button:hover { background-color: rgba(0,0,0,0.07); }"
    ".sm-tile .sm-arrow { border-left: 1px solid rgba(0,0,0,0.10); }"
    ".sm-list { background-color: rgba(0,0,0,0.05); }"
    ".sm-list button:hover { background-color: rgba(0,0,0,0.08); }"
    ".sm-panel scale trough { background-color: rgba(0,0,0,0.15); }"
    ".sm-danger { color: #c01c28; }";

static gboolean
theme_is_dark (void)
{
    GtkSettings *s = gtk_settings_get_default ();
    gboolean prefer = FALSE;
    char *name = NULL;
    g_object_get (s, "gtk-application-prefer-dark-theme", &prefer, "gtk-theme-name", &name, NULL);
    gboolean dark = prefer || (name && g_strrstr (g_ascii_strdown (name, -1), "dark"));
    g_free (name);
    return dark;
}

static void
apply_theme (App *a)
{
    char *css = g_strconcat (CSS_COMMON, theme_is_dark () ? CSS_DARK : CSS_LIGHT, NULL);
    gtk_css_provider_load_from_data (a->css, css, -1, NULL);
    g_free (css);
}

/* ------------------------------------------------------------------ indicators */
static const char *
net_icon (App *a)
{
    if (!a->nm) return "network-offline-symbolic";
    NMActiveConnection *pc = nm_client_get_primary_connection (a->nm);
    if (pc && g_strcmp0 (nm_active_connection_get_connection_type (pc), NM_SETTING_WIRED_SETTING_NAME) == 0)
        return "network-wired-symbolic";
    if (!nm_client_wireless_get_enabled (a->nm))
        return "network-wireless-disabled-symbolic";
    if (!a->ap) return "network-wireless-offline-symbolic";
    return signal_icon (nm_access_point_get_strength (a->ap));
}

static const char *
vol_icon (App *a)
{
    if (!a->have_sink) return "audio-volume-muted-symbolic";
    if (a->muted || a->vol == 0) return "audio-volume-muted-symbolic";
    return a->vol > 66 ? "audio-volume-high-symbolic" : a->vol > 33 ? "audio-volume-medium-symbolic"
                                                                    : "audio-volume-low-symbolic";
}

static gboolean
battery_state (App *a, int *pct, gboolean *charging)
{
    if (!a->bat) return FALSE;
    gboolean present = FALSE;
    gdouble p = 0;
    guint state = 0, kind = 0;
    g_object_get (a->bat, "is-present", &present, "percentage", &p, "state", &state, "kind", &kind, NULL);
    if (!present || kind != UP_DEVICE_KIND_BATTERY) return FALSE;
    *pct = (int) round (p);
    *charging = state == UP_DEVICE_STATE_CHARGING || state == UP_DEVICE_STATE_FULLY_CHARGED ||
                state == UP_DEVICE_STATE_PENDING_CHARGE;
    return TRUE;
}

static char *
bat_icon_name (int pct, gboolean charging)
{
    int lvl = CLAMP ((int) round (pct / 10.0) * 10, 0, 100);
    return g_strdup_printf ("battery-level-%d%s-symbolic", lvl, charging ? "-charging" : "");
}

static gboolean
bt_powered (App *a)
{
    if (!a->bt) return FALSE;
    GVariant *v = g_dbus_proxy_get_cached_property (a->bt, "Powered");
    gboolean on = v ? g_variant_get_boolean (v) : FALSE;
    if (v) g_variant_unref (v);
    return on;
}

static gboolean
bt_present (App *a)
{
    /* hardware decides: the tile stays (as Off) when bluetoothd is down or blocked */
    GVariant *v = a->bt ? g_dbus_proxy_get_cached_property (a->bt, "Powered") : NULL;
    if (v) { g_variant_unref (v); return TRUE; }
    return g_file_test ("/sys/class/bluetooth/hci0", G_FILE_TEST_EXISTS);
}

static gboolean
dnd_on (App *a)
{
    return a->notifyd && xfconf_channel_get_bool (a->notifyd, "/do-not-disturb", FALSE);
}

/* ------------------------------------------------------------------ power mode */
static gboolean
power_saver_read (void)
{
    char *txt = NULL;
    gboolean on = g_file_get_contents (POWER_MODE_CONF, &txt, NULL, NULL)
                  && strstr (txt, "\nTLP_DEFAULT_MODE=BAT") != NULL;
    g_free (txt);
    return on;
}

static const char *
mode_icon (App *a)
{
    return a->saver ? "power-profile-power-saver-symbolic" : "power-profile-performance-symbolic";
}

/* Battery saver also suspends the laptop after this many idle minutes on battery.
 * xfce4-power-manager does the work and skips it while a video is playing. */
#define SAVER_SLEEP_MIN 15

static void
autosleep_apply (App *a)
{
    XfconfChannel *c = xfconf_channel_get ("xfce4-power-manager");
    guint want = a->saver ? SAVER_SLEEP_MIN : 0;
    if (xfconf_channel_get_uint (c, "/xfce4-power-manager/inactivity-on-battery", 0) == want) return;
    if (want) xfconf_channel_set_uint (c, "/xfce4-power-manager/inactivity-sleep-mode-on-battery", 1);  /* suspend */
    xfconf_channel_set_uint (c, "/xfce4-power-manager/inactivity-on-battery", want);
}

static void
on_mode_file (GFileMonitor *m, GFile *f, GFile *o, GFileMonitorEvent ev, App *a)
{
    a->saver = power_saver_read ();
    autosleep_apply (a);
    update_indicators (a);
}

static char *last_state;

static void
update_indicators (App *a)
{
    int pct = 0;
    gboolean ch = FALSE;
    /* Skip all widget work when nothing visible changed: NetworkManager reports signal
     * strength every few seconds, and redrawing for nothing wakes up the X connection. */
    char *ssid0 = ssid_of (a->ap);
    gboolean hb = battery_state (a, &pct, &ch);
    char *state = g_strdup_printf ("%d|%s|%s|%d|%d|%d|%d|%s|%d|%d", a->saver, net_icon (a), vol_icon (a), hb, pct, ch,
                                   dnd_on (a), ssid0 ? ssid0 : "", a->vol, a->muted);
    g_free (ssid0);
    if (g_strcmp0 (state, last_state) == 0) { g_free (state); return; }
    g_free (last_state);
    last_state = state;
    set_icon (a->img_net, net_icon (a));
    set_icon (a->img_vol, vol_icon (a));
    set_icon (a->img_mode, mode_icon (a));
    toggle_class (a->img_mode, "sm-saver", a->saver);   /* green = battery saver */
    if (battery_state (a, &pct, &ch)) {
        char *n = bat_icon_name (pct, ch), *t = g_strdup_printf ("%d%%", pct);
        set_icon (a->img_bat, n);
        gtk_label_set_text (GTK_LABEL (a->lbl_bat), t);
        gtk_widget_show (a->img_bat);
        gtk_widget_show (a->lbl_bat);
        g_free (n); g_free (t);
    } else {
        gtk_widget_hide (a->img_bat);
        gtk_widget_hide (a->lbl_bat);
    }
    gtk_widget_set_visible (a->img_dnd, dnd_on (a));

    char *ssid = ssid_of (a->ap);
    GString *tip = g_string_new (NULL);
    g_string_append_printf (tip, "Wi-Fi: %s\n", ssid ? ssid : (a->nm && !nm_client_wireless_get_enabled (a->nm) ? "off" : "not connected"));
    if (a->have_sink) g_string_append_printf (tip, "Volume: %s", a->muted ? "muted" : "");
    if (a->have_sink && !a->muted) g_string_append_printf (tip, "%d%%", a->vol);
    if (battery_state (a, &pct, &ch)) g_string_append_printf (tip, "\nBattery: %d%%%s", pct, ch ? " (charging)" : "");
    g_string_append_printf (tip, "\nPower mode: %s", a->saver ? "battery saver" : "full speed");
    gtk_widget_set_tooltip_text (a->button, tip->str);
    g_string_free (tip, TRUE);
    g_free (ssid);

    if (a->popup && gtk_widget_get_visible (a->popup))
        sync_popup (a);
}

/* ------------------------------------------------------------------ PulseAudio */
static void pa_connect (App *a);

static void
sink_info_cb (pa_context *c, const pa_sink_info *i, int eol, void *ud)
{
    App *a = ud;
    if (a->dead) return;
    if (eol > 0 || !i) return;
    a->cv = i->volume;
    a->vol = (int) round (pa_cvolume_avg (&i->volume) * 100.0 / PA_VOLUME_NORM);
    a->muted = i->mute;
    a->have_sink = TRUE;
    update_indicators (a);
}

static void
server_info_cb (pa_context *c, const pa_server_info *i, void *ud)
{
    App *a = ud;
    if (a->dead) return;
    if (!i || !i->default_sink_name) return;
    g_free (a->sink);
    a->sink = g_strdup (i->default_sink_name);
    pa_operation *o = pa_context_get_sink_info_by_name (c, a->sink, sink_info_cb, a);
    if (o) pa_operation_unref (o);
}

static void
subscribe_cb (pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *ud)
{
    App *a = ud;
    if (a->dead) return;
    pa_operation *o = NULL;
    switch (t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) {
    case PA_SUBSCRIPTION_EVENT_SERVER:
        o = pa_context_get_server_info (c, server_info_cb, a);
        break;
    case PA_SUBSCRIPTION_EVENT_SINK:
        if (a->sink) o = pa_context_get_sink_info_by_name (c, a->sink, sink_info_cb, a);
        break;
    }
    if (o) pa_operation_unref (o);
}

static gboolean
pa_reconnect (gpointer ud)
{
    App *a = ud;
    a->pa_timer = 0;
    if (!a->dead) pa_connect (a);
    return G_SOURCE_REMOVE;
}

/* Never unref a pa_context from inside its own state callback: free it here. */
static gboolean
pa_unref_idle (gpointer ud)
{
    App *a = ud;
    a->pa_unref_id = 0;
    if (a->pa_stale) {
        pa_context_unref (a->pa_stale);
        a->pa_stale = NULL;
    }
    return G_SOURCE_REMOVE;
}

static void
pa_state_cb (pa_context *c, void *ud)
{
    App *a = ud;
    if (a->pa != c) return;               /* stale or duplicate notification */
    switch (pa_context_get_state (c)) {
    case PA_CONTEXT_READY: {
        pa_context_set_subscribe_callback (c, subscribe_cb, a);
        pa_operation *o = pa_context_subscribe (c, PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL);
        if (o) pa_operation_unref (o);
        o = pa_context_get_server_info (c, server_info_cb, a);
        if (o) pa_operation_unref (o);
        break;
    }
    case PA_CONTEXT_FAILED:
    case PA_CONTEXT_TERMINATED:
        a->have_sink = FALSE;
        /* detach now, unref outside this callback */
        pa_context_set_state_callback (c, NULL, NULL);
        a->pa = NULL;
        if (a->pa_stale && a->pa_stale != c) pa_context_unref (a->pa_stale);
        a->pa_stale = c;
        if (!a->pa_unref_id) a->pa_unref_id = g_idle_add (pa_unref_idle, a);
        if (!a->pa_timer) a->pa_timer = g_timeout_add_seconds (3, pa_reconnect, a);
        update_indicators (a);
        break;
    default:
        break;
    }
}

static void
pa_connect (App *a)
{
    if (a->dead || a->pa) return;         /* one context at a time */
    if (!a->pml) a->pml = pa_glib_mainloop_new (NULL);
    if (!a->pml) return;
    pa_context *c = pa_context_new (pa_glib_mainloop_get_api (a->pml), "sysmenu");
    if (!c) return;
    a->pa = c;
    pa_context_set_state_callback (c, pa_state_cb, a);
    if (pa_context_connect (c, NULL, PA_CONTEXT_NOFAIL, NULL) < 0) {
        /* the state callback may already have detached and queued c for unref */
        pa_context_set_state_callback (c, NULL, NULL);
        if (a->pa == c) {
            pa_context_unref (c);
            a->pa = NULL;
        }
        if (!a->pa_timer) a->pa_timer = g_timeout_add_seconds (3, pa_reconnect, a);
    }
}

static void
pa_set_volume (App *a, int pct)
{
    if (!a->pa || !a->sink || !a->have_sink) return;
    pa_cvolume v = a->cv;
    pa_cvolume_scale (&v, (pa_volume_t) ((double) pct * PA_VOLUME_NORM / 100.0));
    pa_operation *o = pa_context_set_sink_volume_by_name (a->pa, a->sink, &v, NULL, NULL);
    if (o) pa_operation_unref (o);
    if (a->muted && pct > 0) {
        o = pa_context_set_sink_mute_by_name (a->pa, a->sink, 0, NULL, NULL);
        if (o) pa_operation_unref (o);
    }
}

static void
pa_toggle_mute (App *a)
{
    if (!a->pa || !a->sink) return;
    pa_operation *o = pa_context_set_sink_mute_by_name (a->pa, a->sink, !a->muted, NULL, NULL);
    if (o) pa_operation_unref (o);
}

/* ------------------------------------------------------------------ backlight */
static void
backlight_init (App *a)
{
    GDir *d = g_dir_open ("/sys/class/backlight", 0, NULL);
    const char *n;
    if (!d) return;
    while ((n = g_dir_read_name (d))) {
        char *p = g_build_filename ("/sys/class/backlight", n, NULL);
        char *mx = g_build_filename (p, "max_brightness", NULL), *s = NULL;
        if (g_file_get_contents (mx, &s, NULL, NULL)) {
            a->bl_max = atoi (s);
            a->bl_name = g_strdup (n);
            a->bl_path = g_build_filename (p, "brightness", NULL);
        }
        g_free (s); g_free (mx); g_free (p);
        if (a->bl_name) break;
    }
    g_dir_close (d);
}

static int
backlight_read (App *a)
{
    char *s = NULL;
    int v = -1;
    if (a->bl_path && a->bl_max > 0 && g_file_get_contents (a->bl_path, &s, NULL, NULL))
        v = (int) round (atoi (s) * 100.0 / a->bl_max);
    g_free (s);
    return v;
}

static gboolean
backlight_apply (gpointer ud)
{
    App *a = ud;
    a->br_apply_id = 0;
    GDBusConnection *sys = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!sys) return G_SOURCE_REMOVE;
    guint32 raw = (guint32) ((long) a->bl_max * CLAMP (a->br_pending, 0, 100) / 100);
    g_dbus_connection_call (sys, "org.freedesktop.login1", "/org/freedesktop/login1/session/auto",
                            "org.freedesktop.login1.Session", "SetBrightness",
                            g_variant_new ("(ssu)", "backlight", a->bl_name, raw),
                            NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
    g_object_unref (sys);
    return G_SOURCE_REMOVE;
}

static gboolean
backlight_poll (gpointer ud)
{
    /* runs only while the popup is open, to follow other tools (keys, touchpad gestures) */
    App *a = ud;
    if (g_get_monotonic_time () - a->br_user_ts < 600000) return G_SOURCE_CONTINUE;
    int v = backlight_read (a);
    if (v >= 0 && (int) gtk_range_get_value (GTK_RANGE (a->br_scale)) != v) {
        a->updating = TRUE;
        gtk_range_set_value (GTK_RANGE (a->br_scale), v);
        a->updating = FALSE;
    }
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ NetworkManager */
static void
on_ap_strength (GObject *o, GParamSpec *p, App *a)
{
    update_indicators (a);
}

static void
track_active_ap (App *a)
{
    NMAccessPoint *ap = a->wifi ? nm_device_wifi_get_active_access_point (a->wifi) : NULL;
    if (ap == a->ap) return;
    if (a->ap && a->ap_strength_id) g_signal_handler_disconnect (a->ap, a->ap_strength_id);
    a->ap_strength_id = 0;
    g_clear_object (&a->ap);
    if (ap) {
        a->ap = g_object_ref (ap);
        a->ap_strength_id = g_signal_connect (ap, "notify::strength", G_CALLBACK (on_ap_strength), a);
    }
}

static void
on_nm_change (GObject *o, GParamSpec *p, App *a)
{
    track_active_ap (a);
    update_indicators (a);
}

static gboolean
list_refresh_idle (gpointer ud)
{
    App *a = ud;
    a->list_refresh_id = 0;
    if (a->popup && gtk_widget_get_visible (a->popup) && gtk_revealer_get_reveal_child (GTK_REVEALER (a->wifi_rev)))
        fill_networks (a);
    return G_SOURCE_REMOVE;
}

static void
on_ap_list_change (NMDeviceWifi *d, NMAccessPoint *ap, App *a)
{
    if (!a->list_refresh_id) a->list_refresh_id = g_timeout_add (400, list_refresh_idle, a);
}

/* Follow the Wi-Fi device: a driver reload, USB adapter or NetworkManager restart replaces
 * the NMDevice object, so a device cached at login would stay dead until the next login. */
static void
find_wifi_device (App *a)
{
    const GPtrArray *devs = nm_client_get_devices (a->nm);
    NMDevice *found = NULL;
    for (guint i = 0; devs && i < devs->len; i++) {
        NMDevice *d = g_ptr_array_index (devs, i);
        if (!NM_IS_DEVICE_WIFI (d)) continue;
        if (d == (NMDevice *) a->wifi) return;      /* still present */
        if (!found) found = d;
    }
    if (a->wifi) {
        g_signal_handlers_disconnect_by_data (a->wifi, a);
        g_clear_object (&a->wifi);
    }
    g_clear_object (&a->pending_ap);
    if (a->pw_box) gtk_widget_hide (a->pw_box);
    if (found) {
        a->wifi = g_object_ref (NM_DEVICE_WIFI (found));
        g_signal_connect (found, "notify::active-access-point", G_CALLBACK (on_nm_change), a);
        g_signal_connect (found, "notify::state", G_CALLBACK (on_nm_change), a);
        g_signal_connect (found, "access-point-added", G_CALLBACK (on_ap_list_change), a);
        g_signal_connect (found, "access-point-removed", G_CALLBACK (on_ap_list_change), a);
    }
    track_active_ap (a);
    if (a->net_list) fill_networks (a);             /* drop rows of the old device */
}

static void
on_nm_devices (GObject *o, GParamSpec *p, App *a)
{
    find_wifi_device (a);
    on_nm_change (o, p, a);
    if (a->popup && gtk_widget_get_visible (a->popup)) sync_popup (a);
}

static void
nm_ready (GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GError *err = NULL;
    a->nm = nm_client_new_finish (res, &err);
    if (a->dead) {
        g_clear_object (&a->nm);
        if (err) g_error_free (err);
        app_unref (a);
        return;
    }
    if (!a->nm) {
        if (err && !g_error_matches (err, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            g_warning ("sysmenu: NetworkManager: %s", err->message);
        if (err) g_error_free (err);
        app_unref (a);
        return;
    }
    if (err) g_error_free (err);
    find_wifi_device (a);
    g_signal_connect (a->nm, "notify::wireless-enabled", G_CALLBACK (on_nm_change), a);
    g_signal_connect (a->nm, "notify::primary-connection", G_CALLBACK (on_nm_change), a);
    g_signal_connect (a->nm, "notify::devices", G_CALLBACK (on_nm_devices), a);
    track_active_ap (a);
    update_indicators (a);
    app_unref (a);
}

static void
nm_set_radio (App *a, const char *prop, gboolean on)
{
    if (!a->nm) return;
    nm_client_dbus_set_property (a->nm, NM_DBUS_PATH, NM_DBUS_INTERFACE, prop,
                                 g_variant_new_boolean (on), -1, NULL, NULL, NULL);
}

/* ------------------------------------------------------------------ BlueZ */
static void
bt_set_powered (App *a, gboolean on)
{
    GDBusConnection *c = a->bt ? g_dbus_proxy_get_connection (a->bt) : NULL;
    if (!c) return;
    g_dbus_connection_call (c, "org.bluez", g_dbus_proxy_get_object_path (a->bt),
                            "org.freedesktop.DBus.Properties", "Set",
                            g_variant_new ("(ssv)", "org.bluez.Adapter1", "Powered", g_variant_new_boolean (on)),
                            NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

/* After rfkill unblock the adapter needs a moment before it accepts Powered. */
static gboolean
bt_on_retry (gpointer ud)
{
    App *a = ud;
    if (bt_powered (a) || ++a->bt_tries > 12) { a->bt_on_id = 0; return G_SOURCE_REMOVE; }
    bt_set_powered (a, TRUE);
    return G_SOURCE_CONTINUE;
}

static void bt_ready (GObject *src, GAsyncResult *res, gpointer ud);

static void
bt_load (App *a)
{
    app_ref (a);
    g_dbus_proxy_new_for_bus (G_BUS_TYPE_SYSTEM, G_DBUS_PROXY_FLAGS_NONE, NULL, "org.bluez", "/org/bluez/hci0",
                              "org.bluez.Adapter1", a->cancel, bt_ready, a);
}

/* bluetoothd (re)started: the adapter object appears after the bus name, so load it again */
static void
on_bt_added (GDBusConnection *c, const char *sender, const char *path, const char *iface,
             const char *sig, GVariant *par, gpointer ud)
{
    const char *obj = NULL;
    g_variant_get_child (par, 0, "&o", &obj);
    if (!g_strcmp0 (obj, "/org/bluez/hci0")) bt_load (ud);
    else if (obj && g_str_has_prefix (obj, "/org/bluez/hci") && g_str_has_prefix (strrchr (obj, '/'), "/dev_")) bt_audit (ud);
}

static void
on_bt_props (GDBusProxy *p, GVariant *changed, GStrv inval, App *a)
{
    bt_adapter_changed (a);
    if (a->popup && gtk_widget_get_visible (a->popup)) sync_popup (a);
}

static void
bt_ready (GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GError *err = NULL;
    GDBusProxy *p = g_dbus_proxy_new_for_bus_finish (res, &err);
    if (err) g_error_free (err);
    if (a->dead) {
        g_clear_object (&p);
        app_unref (a);
        return;
    }
    if (p) {
        if (a->bt) {
            g_signal_handlers_disconnect_by_data (a->bt, a);
            g_object_unref (a->bt);
        }
        a->bt = p;
        if (!a->bt_sub) {
            a->bt_conn = g_object_ref (g_dbus_proxy_get_connection (p));
            a->bt_sub = g_dbus_connection_signal_subscribe (a->bt_conn, "org.bluez", "org.freedesktop.DBus.ObjectManager",
                                                            "InterfacesAdded", "/", NULL, G_DBUS_SIGNAL_FLAGS_NONE,
                                                            on_bt_added, a, NULL);
            a->bt_guard_id = g_dbus_connection_signal_subscribe (a->bt_conn, "org.bluez", "org.freedesktop.DBus.Properties",
                                                                 "PropertiesChanged", NULL, "org.bluez.Device1",
                                                                 G_DBUS_SIGNAL_FLAGS_NONE, on_bt_guard, a, NULL);
        }
        bt_audit (a);
        sync_popup (a);
        g_signal_connect (a->bt, "g-properties-changed", G_CALLBACK (on_bt_props), a);
        g_signal_connect_swapped (a->bt, "notify::g-name-owner", G_CALLBACK (sync_popup), a);
    }
    app_unref (a);
}

/* ------------------------------------------------------------------ popup: sync */
typedef struct { GtkWidget *box, *main, *icon, *title, *sub; } Tile;

static void
tile_set (GtkWidget *tile, gboolean on, const char *sub, const char *icon_name)
{
    Tile *t = g_object_get_data (G_OBJECT (tile), "tile");
    toggle_class (tile, "on", on);
    gtk_label_set_text (GTK_LABEL (t->sub), sub);
    if (icon_name) set_icon (t->icon, icon_name);
}

static void
sync_popup (App *a)
{
    if (!a->popup) return;
    int pct = 0;
    gboolean ch = FALSE;
    a->updating = TRUE;
    if (battery_state (a, &pct, &ch)) {
        char *n = bat_icon_name (pct, ch), *t = g_strdup_printf ("%d%%", pct);
        set_icon (a->bat_img, n);
        gtk_label_set_text (GTK_LABEL (a->bat_lbl), t);
        g_free (n); g_free (t);
    } else {
        gtk_label_set_text (GTK_LABEL (a->bat_lbl), "");
        set_icon (a->bat_img, "ac-adapter-symbolic");
    }
    set_icon (a->vol_btn_img, vol_icon (a));
    if (g_get_monotonic_time () - a->vol_user_ts > 400000)
        gtk_range_set_value (GTK_RANGE (a->vol_scale), a->muted ? 0 : a->vol);
    gtk_widget_set_sensitive (a->vol_scale, a->have_sink);
    a->updating = FALSE;

    gboolean wifi_on = a->nm && nm_client_wireless_get_enabled (a->nm);
    char *ssid = ssid_of (a->ap);
    tile_set (a->t_wifi, wifi_on, ssid ? ssid : (wifi_on ? "Not connected" : "Off"), net_icon (a));
    g_free (ssid);
    gtk_widget_set_visible (a->t_wifi, a->wifi != NULL);
    gboolean bt = bt_powered (a);
    tile_set (a->t_bt, bt, bt ? "On" : "Off", bt ? "bluetooth-active-symbolic" : "bluetooth-disabled-symbolic");
    gtk_widget_set_visible (a->t_bt, bt_present (a));
    gboolean dnd = dnd_on (a);
    tile_set (a->t_dnd, dnd, dnd ? "On" : "Off", NULL);
    gboolean air = a->nm && !wifi_on && !bt;
    tile_set (a->t_air, air, air ? "On" : "Off", NULL);
    tile_set (a->t_mode, a->saver, a->saver ? "On" : "Off (full speed)", mode_icon (a));
}

/* ------------------------------------------------------------------ workspaces */
static int
ws_count (App *a, int *cur)
{
    WnckWorkspace *ws = a->screen ? wnck_screen_get_active_workspace (a->screen) : NULL;
    if (!ws) { if (cur) *cur = 0; return 1; }
    int sw = wnck_screen_get_width (a->screen);
    if (wnck_workspace_is_virtual (ws)) {
        int n = MAX (1, wnck_workspace_get_width (ws) / sw);
        if (cur) *cur = wnck_workspace_get_viewport_x (ws) / sw;
        return n;
    }
    if (cur) *cur = wnck_workspace_get_number (ws);
    return wnck_screen_get_workspace_count (a->screen);
}

static gboolean
ws_dots_draw (GtkWidget *w, cairo_t *cr, App *a)
{
    int cur = 0, n = ws_count (a, &cur);
    int h = gtk_widget_get_allocated_height (w);
    GdkRGBA fg;
    GtkStyleContext *sc = gtk_widget_get_style_context (w);
    gtk_style_context_get_color (sc, gtk_style_context_get_state (sc), &fg);
    for (int i = 0; i < n; i++) {
        double cx = 4 + i * 10, cy = h / 2.0;
        if (i == cur) {                      /* current: a small pill */
            cairo_new_sub_path (cr);
            cairo_arc (cr, cx - 1.5, cy, 3, G_PI / 2, 3 * G_PI / 2);
            cairo_arc (cr, cx + 1.5, cy, 3, -G_PI / 2, G_PI / 2);
            cairo_close_path (cr);
            cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 1.0);
        } else {
            cairo_arc (cr, cx, cy, 2.5, 0, 2 * G_PI);
            cairo_set_source_rgba (cr, fg.red, fg.green, fg.blue, 0.40);
        }
        cairo_fill (cr);
    }
    return TRUE;
}

static void
ws_refresh (App *a)
{
    int n = ws_count (a, NULL);
    gtk_widget_set_size_request (a->ws_dots, n * 10 + 2, 16);
    gtk_widget_queue_draw (a->ws_dots);
    if (a->ws_count) {
        char t[8];
        g_snprintf (t, sizeof t, "%d", n);
        gtk_label_set_text (GTK_LABEL (a->ws_count), t);
    }
}

static void on_ws_changed (WnckScreen *s, App *a) { ws_refresh (a); }

static gboolean
remaximize (gpointer ud)
{
    if (WNCK_IS_WINDOW (ud)) wnck_window_maximize (ud);
    g_object_unref (ud);
    return G_SOURCE_REMOVE;
}

static void
ws_set_count (App *a, int n)
{
    int cur = 0, old = ws_count (a, &cur);
    n = CLAMP (n, 1, 12);
    if (n == old || !a->screen) return;
    int sw = wnck_screen_get_width (a->screen);
    WnckWorkspace *ws = wnck_screen_get_active_workspace (a->screen);
    if (n < old && ws && wnck_workspace_is_virtual (ws)) {
        /* never lose windows: bring those living on removed workspaces to the last one kept */
        int vx = wnck_workspace_get_viewport_x (ws);
        for (GList *l = wnck_screen_get_windows (a->screen); l; l = l->next) {
            WnckWindow *w = l->data;
            if (wnck_window_is_sticky (w) || wnck_window_is_skip_tasklist (w)) continue;
            int x, y, ww, wh;
            wnck_window_get_geometry (w, &x, &y, &ww, &wh);
            int vp = (vx + x + ww / 2) / sw;
            if (vp < n) continue;
            gboolean maxed = wnck_window_is_maximized (w);
            if (maxed) wnck_window_unmaximize (w);
            int dx = ((n - 1) - vp) * sw;
            wnck_window_set_geometry (w, WNCK_WINDOW_GRAVITY_STATIC, WNCK_WINDOW_CHANGE_X | WNCK_WINDOW_CHANGE_Y,
                                      x + dx, y, ww, wh);
            if (maxed) g_timeout_add (150, remaximize, g_object_ref (w));
        }
        if (cur >= n) wnck_screen_move_viewport (a->screen, (n - 1) * sw, 0);
    }
    GDBusConnection *bus = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus) {
        g_dbus_connection_call (bus, "org.freedesktop.compiz", "/org/freedesktop/compiz/core/screen0/hsize",
                                "org.freedesktop.compiz", "set", g_variant_new ("(i)", n), NULL,
                                G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
        g_object_unref (bus);
    }
}

static void on_ws_minus (GtkButton *b, App *a) { ws_set_count (a, ws_count (a, NULL) - 1); }
static void on_ws_plus (GtkButton *b, App *a) { ws_set_count (a, ws_count (a, NULL) + 1); }

/* ------------------------------------------------------------------ popup: actions */
static gboolean
screenshot_later (gpointer ud)
{
    /* without arguments xfce4-screenshooter offers: region / window / whole screen */
    spawn ("xfce4-screenshooter");
    return G_SOURCE_REMOVE;
}

static void
on_screenshot (GtkButton *b, App *a)
{
    popup_close (a);
    g_timeout_add (250, screenshot_later, NULL);
}

static void on_settings (GtkButton *b, App *a) { popup_close (a); spawn ("xfce4-settings-manager"); }
static void on_lock (GtkButton *b, App *a) { popup_close (a); spawn ("xflock4"); }

static const char *POWER_LABEL[4] = { "Suspend", "Restart…", "Power Off…", "Log Out…" };
static const char *POWER_CONFIRM[4] = { NULL, "Click again to restart", "Click again to power off", "Click again to log out" };
static const char *POWER_CMD[4] = { "xfce4-session-logout --suspend", "xfce4-session-logout --reboot",
                                    "xfce4-session-logout --halt", "xfce4-session-logout --logout" };

static void
reset_confirm (App *a)
{
    a->confirm = -1;
    for (int i = 0; i < 4; i++) {
        gtk_label_set_text (GTK_LABEL (a->power_lbl[i]), POWER_LABEL[i]);
        toggle_class (a->power_lbl[i], "sm-danger", FALSE);
    }
}

static void relayout_later (App *a);
static void popup_place_later (App *a);

static void
on_power (GtkButton *b, App *a)
{
    bt_list_stop (a);
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->wifi_rev), FALSE);
    reset_confirm (a);
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->power_rev),
                                   !gtk_revealer_get_reveal_child (GTK_REVEALER (a->power_rev)));
    relayout_later (a);
}

static void
on_power_item (GtkButton *b, App *a)
{
    int i = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (b), "idx"));
    if (i != 0 && a->confirm != i) {
        reset_confirm (a);
        a->confirm = i;
        gtk_label_set_text (GTK_LABEL (a->power_lbl[i]), POWER_CONFIRM[i]);
        toggle_class (a->power_lbl[i], "sm-danger", TRUE);
        return;
    }
    popup_close (a);
    spawn (POWER_CMD[i]);
}

static void
on_volume (GtkRange *r, App *a)
{
    if (a->updating) return;
    a->vol_user_ts = g_get_monotonic_time ();
    pa_set_volume (a, (int) gtk_range_get_value (r));
}

static void on_mute (GtkButton *b, App *a) { pa_toggle_mute (a); }

static void
on_brightness (GtkRange *r, App *a)
{
    if (a->updating || !a->bl_name) return;
    a->br_user_ts = g_get_monotonic_time ();
    a->br_pending = (int) gtk_range_get_value (r);
    if (!a->br_apply_id) a->br_apply_id = g_timeout_add (30, backlight_apply, a);
}

static void
on_wifi_toggle (GtkButton *b, App *a)
{
    if (a->nm) nm_set_radio (a, "WirelessEnabled", !nm_client_wireless_get_enabled (a->nm));
}

static void
on_bt_toggle (GtkButton *b, App *a)
{
    gboolean on = !bt_powered (a);
    if (a->bt_on_id) { g_source_remove (a->bt_on_id); a->bt_on_id = 0; }
    if (!on) { bt_set_powered (a, FALSE); return; }
    spawn ("/usr/sbin/rfkill unblock bluetooth");
    a->bt_tries = 0;
    a->bt_on_id = g_timeout_add (250, bt_on_retry, a);
}

static void
on_dnd_toggle (GtkButton *b, App *a)
{
    if (a->notifyd) xfconf_channel_set_bool (a->notifyd, "/do-not-disturb", !dnd_on (a));
}

static void
on_mode_toggle (GtkButton *b, App *a)
{
    spawn (a->saver ? "mode-daya penuh" : "mode-daya hemat");   /* the file monitor updates the UI */
}

static void
on_air_toggle (GtkButton *b, App *a)
{
    gboolean air = a->nm && !nm_client_wireless_get_enabled (a->nm) && !bt_powered (a);
    if (!air) {
        nm_set_radio (a, "WirelessEnabled", FALSE);
        nm_set_radio (a, "WwanEnabled", FALSE);
        bt_set_powered (a, FALSE);
    } else {
        nm_set_radio (a, "WirelessEnabled", TRUE);
        nm_set_radio (a, "WwanEnabled", TRUE);
    }
}

/* ------------------------------------------------------------------ Wi-Fi list */
static gboolean
ap_secured (NMAccessPoint *ap)
{
    return nm_access_point_get_flags (ap) != NM_802_11_AP_FLAGS_NONE ||
           nm_access_point_get_wpa_flags (ap) != NM_802_11_AP_SEC_NONE ||
           nm_access_point_get_rsn_flags (ap) != NM_802_11_AP_SEC_NONE;
}

/* WPA-Enterprise (802.1X, e.g. myITS-WiFi / eduroam): needs username + password */
static gboolean
ap_enterprise (NMAccessPoint *ap)
{
    guint32 f = nm_access_point_get_wpa_flags (ap) | nm_access_point_get_rsn_flags (ap);
    return (f & NM_802_11_AP_SEC_KEY_MGMT_802_1X) &&
           !(f & (NM_802_11_AP_SEC_KEY_MGMT_PSK | NM_802_11_AP_SEC_KEY_MGMT_SAE));
}

static void
new_ac_clear (App *a)
{
    if (a->new_ac && a->new_ac_id) g_signal_handler_disconnect (a->new_ac, a->new_ac_id);
    a->new_ac_id = 0;
    g_clear_object (&a->new_ac);
    g_clear_object (&a->new_conn);
}

/* A typed password that fails must not stay saved, or the next click would
 * silently reuse it instead of asking again. */
static void
on_new_ac_state (NMActiveConnection *ac, guint state, guint reason, App *a)
{
    if (state == NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
        gtk_label_set_text (GTK_LABEL (a->net_status), "Connected");
        new_ac_clear (a);
    } else if (state == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED) {
        gtk_label_set_text (GTK_LABEL (a->net_status),
                            "Could not connect. Check the username/password and try again.");
        if (a->new_conn) nm_remote_connection_delete_async (a->new_conn, NULL, NULL, NULL);
        new_ac_clear (a);
        relayout_later (a);
    }
}

static GPtrArray *
saved_for_ap (App *a, NMAccessPoint *ap)
{
    const GPtrArray *all = nm_client_get_connections (a->nm);
    GPtrArray *dev = nm_device_filter_connections (NM_DEVICE (a->wifi), all);
    GPtrArray *ok = nm_access_point_filter_connections (ap, dev);
    g_ptr_array_unref (dev);
    return ok;
}

static void
activate_done (GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GError *err = NULL;
    NMActiveConnection *ac = nm_client_activate_connection_finish (NM_CLIENT (src), res, &err);
    if (ac) g_object_unref (ac);
    if (a->dead) {
        if (err) g_error_free (err);
        app_unref (a);
        return;
    }
    if (err) {
        char *m = g_strdup_printf ("Could not connect: %s", err->message);
        gtk_label_set_text (GTK_LABEL (a->net_status), m);
        g_free (m);
        g_error_free (err);
    }
    app_unref (a);
}

static void
add_activate_done (GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GError *err = NULL;
    NMActiveConnection *ac = nm_client_add_and_activate_connection_finish (NM_CLIENT (src), res, &err);
    if (a->dead) {
        g_clear_object (&ac);
        if (err) g_error_free (err);
        app_unref (a);
        return;
    }
    if (err) {
        char *m = g_strdup_printf ("Could not connect: %s", err->message);
        gtk_label_set_text (GTK_LABEL (a->net_status), m);
        g_free (m);
        g_error_free (err);
    } else if (ac) {
        new_ac_clear (a);
        a->new_ac = g_object_ref (ac);
        NMRemoteConnection *rc = nm_active_connection_get_connection (ac);
        a->new_conn = rc ? g_object_ref (rc) : NULL;
        a->new_ac_id = g_signal_connect (ac, "state-changed", G_CALLBACK (on_new_ac_state), a);
        guint st = nm_active_connection_get_state (ac);
        if (st == NM_ACTIVE_CONNECTION_STATE_ACTIVATED || st == NM_ACTIVE_CONNECTION_STATE_DEACTIVATED)
            on_new_ac_state (ac, st, 0, a);
    }
    g_clear_object (&ac);
    app_unref (a);
}

static void
connect_ap (App *a, NMAccessPoint *ap, const char *user, const char *psk)
{
    char *ssid = ssid_of (ap), *msg = g_strdup_printf ("Connecting to %s…", ssid ? ssid : "network");
    gtk_label_set_text (GTK_LABEL (a->net_status), msg);
    g_free (msg); g_free (ssid);
    GPtrArray *saved = saved_for_ap (a, ap);
    if (!psk && saved->len > 0) {
        app_ref (a);
        nm_client_activate_connection_async (a->nm, g_ptr_array_index (saved, 0), NM_DEVICE (a->wifi),
                                             nm_object_get_path (NM_OBJECT (ap)), a->cancel, activate_done, a);
    } else {
        NMConnection *c = NULL;
        if (psk && ap_enterprise (ap)) {
            c = nm_simple_connection_new ();
            NMSetting *s = nm_setting_wireless_security_new ();
            g_object_set (s, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, "wpa-eap", NULL);
            nm_connection_add_setting (c, s);
            NMSetting *x = nm_setting_802_1x_new ();
            nm_setting_802_1x_add_eap_method (NM_SETTING_802_1X (x), "peap");
            g_object_set (x, NM_SETTING_802_1X_IDENTITY, user,
                          NM_SETTING_802_1X_PHASE2_AUTH, "mschapv2",
                          NM_SETTING_802_1X_PASSWORD, psk, NULL);
            nm_connection_add_setting (c, x);
        } else if (psk) {
            guint32 rsn = nm_access_point_get_rsn_flags (ap);
            gboolean sae_only = (rsn & NM_802_11_AP_SEC_KEY_MGMT_SAE) && !(rsn & NM_802_11_AP_SEC_KEY_MGMT_PSK) &&
                                !(nm_access_point_get_wpa_flags (ap) & NM_802_11_AP_SEC_KEY_MGMT_PSK);
            c = nm_simple_connection_new ();
            NMSetting *s = nm_setting_wireless_security_new ();
            g_object_set (s, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, sae_only ? "sae" : "wpa-psk",
                          NM_SETTING_WIRELESS_SECURITY_PSK, psk, NULL);
            nm_connection_add_setting (c, s);
        }
        app_ref (a);
        nm_client_add_and_activate_connection_async (a->nm, c, NM_DEVICE (a->wifi),
                                                     nm_object_get_path (NM_OBJECT (ap)), a->cancel,
                                                     add_activate_done, a);
        if (c) g_object_unref (c);
    }
    g_ptr_array_unref (saved);
}

static void
on_network (GtkButton *b, App *a)
{
    NMAccessPoint *ap = g_object_get_data (G_OBJECT (b), "ap");
    if (!ap || !a->wifi) return;
    if (ap == a->ap) {
        gtk_label_set_text (GTK_LABEL (a->net_status), "Already connected");
        return;
    }
    GPtrArray *saved = saved_for_ap (a, ap);
    gboolean known = saved->len > 0;
    g_ptr_array_unref (saved);
    if (known || !ap_secured (ap)) {
        connect_ap (a, ap, NULL, NULL);
        return;
    }
    g_clear_object (&a->pending_ap);
    a->pending_ap = g_object_ref (ap);
    char *ssid = ssid_of (ap), *ph = g_strdup_printf ("Password for %s", ssid ? ssid : "network");
    gtk_entry_set_text (GTK_ENTRY (a->pw_entry), "");
    gtk_entry_set_placeholder_text (GTK_ENTRY (a->pw_entry), ph);
    gboolean ent = ap_enterprise (ap);
    gboolean its = ssid && (g_str_has_prefix (ssid, "myITS") || !strcmp (ssid, "eduroam"));
    gtk_entry_set_placeholder_text (GTK_ENTRY (a->user_entry), its ? "NRP@student.its.ac.id" : "Username");
    gtk_widget_set_visible (a->user_entry, ent);
    g_free (ph); g_free (ssid);
    gtk_label_set_text (GTK_LABEL (a->net_status), "");
    gtk_widget_show (a->pw_box);      /* not show_all: pw_box is no-show-all */
    gtk_widget_grab_focus (ent ? a->user_entry : a->pw_entry);
    relayout_later (a);
}

static void
on_password (GtkWidget *w, App *a)
{
    const char *pw = gtk_entry_get_text (GTK_ENTRY (a->pw_entry));
    if (!a->wifi || !a->pending_ap || !pw || !*pw) return;
    char *user = NULL;
    if (ap_enterprise (a->pending_ap)) {
        user = g_strstrip (g_strdup (gtk_entry_get_text (GTK_ENTRY (a->user_entry))));
        if (!*user) {
            g_free (user);
            gtk_widget_grab_focus (a->user_entry);
            return;
        }
    }
    gtk_widget_hide (a->pw_box);
    connect_ap (a, a->pending_ap, user, pw);
    gtk_entry_set_text (GTK_ENTRY (a->pw_entry), "");
    g_free (user);
    g_clear_object (&a->pending_ap);
}

static void
on_user_enter (GtkWidget *w, App *a)
{
    gtk_widget_grab_focus (a->pw_entry);
}

static gint
ap_cmp (gconstpointer x, gconstpointer y, gpointer ud)
{
    App *a = ud;
    NMAccessPoint *p = *(NMAccessPoint **) x, *q = *(NMAccessPoint **) y;
    if (p == a->ap) return -1;
    if (q == a->ap) return 1;
    return (int) nm_access_point_get_strength (q) - (int) nm_access_point_get_strength (p);
}

static void
fill_networks (App *a)
{
    GList *kids = gtk_container_get_children (GTK_CONTAINER (a->net_list));
    for (GList *l = kids; l; l = l->next) gtk_widget_destroy (l->data);
    g_list_free (kids);
    if (!a->wifi) return;
    const GPtrArray *aps = nm_device_wifi_get_access_points (a->wifi);
    GPtrArray *sorted = g_ptr_array_new ();
    GHashTable *seen = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; aps && i < aps->len; i++) g_ptr_array_add (sorted, g_ptr_array_index (aps, i));
    g_ptr_array_sort_with_data (sorted, ap_cmp, a);
    int shown = 0;
    for (guint i = 0; i < sorted->len && shown < 25; i++) {
        NMAccessPoint *ap = g_ptr_array_index (sorted, i);
        char *ssid = ssid_of (ap);
        if (!ssid || !*ssid || g_hash_table_contains (seen, ssid)) { g_free (ssid); continue; }
        g_hash_table_add (seen, g_strdup (ssid));
        GtkWidget *b = gtk_button_new ();
        GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_pack_start (GTK_BOX (row), icon (signal_icon (nm_access_point_get_strength (ap)), 16), FALSE, FALSE, 0);
        GtkWidget *l = gtk_label_new (ssid);
        gtk_label_set_xalign (GTK_LABEL (l), 0);
        gtk_label_set_ellipsize (GTK_LABEL (l), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start (GTK_BOX (row), l, TRUE, TRUE, 0);
        if (ap_secured (ap)) gtk_box_pack_end (GTK_BOX (row), icon ("changes-prevent-symbolic", 16), FALSE, FALSE, 0);
        if (ap == a->ap) gtk_box_pack_end (GTK_BOX (row), icon ("object-select-symbolic", 16), FALSE, FALSE, 0);
        gtk_container_add (GTK_CONTAINER (b), row);
        g_object_set_data_full (G_OBJECT (b), "ap", g_object_ref (ap), g_object_unref);
        g_signal_connect (b, "clicked", G_CALLBACK (on_network), a);
        gtk_container_add (GTK_CONTAINER (a->net_list), b);
        shown++;
        g_free (ssid);
    }
    g_hash_table_destroy (seen);
    g_ptr_array_unref (sorted);
    if (!shown) {
        GtkWidget *l = gtk_label_new ("No networks found");
        add_class (l, "sm-dim");
        gtk_container_add (GTK_CONTAINER (a->net_list), l);
    }
    gtk_widget_show_all (a->net_list);
    relayout_later (a);
}

static gboolean
clear_status (gpointer ud)
{
    App *a = ud;
    a->clear_status_id = 0;
    if (g_strcmp0 (gtk_label_get_text (GTK_LABEL (a->net_status)), "Scanning…") == 0)
        gtk_label_set_text (GTK_LABEL (a->net_status), "");
    return G_SOURCE_REMOVE;
}

static void
on_rescan (GtkButton *b, App *a)
{
    if (!a->wifi) return;
    gtk_label_set_text (GTK_LABEL (a->net_status), "Scanning…");
    nm_device_wifi_request_scan_async (a->wifi, NULL, NULL, NULL);
    if (a->clear_status_id) g_source_remove (a->clear_status_id);
    a->clear_status_id = g_timeout_add_seconds (4, clear_status, a);
}

static void
on_wifi_arrow (GtkButton *b, App *a)
{
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->power_rev), FALSE);
    bt_list_stop (a);
    gboolean show = !gtk_revealer_get_reveal_child (GTK_REVEALER (a->wifi_rev));
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->wifi_rev), show);
    if (show && a->wifi) {
        fill_networks (a);
        gtk_label_set_text (GTK_LABEL (a->net_status), "Scanning…");
        nm_device_wifi_request_scan_async (a->wifi, NULL, NULL, NULL);
        if (a->clear_status_id) g_source_remove (a->clear_status_id);
        a->clear_status_id = g_timeout_add_seconds (5, clear_status, a);
    }
    relayout_later (a);
}

static void on_net_settings (GtkButton *b, App *a) { popup_close (a); spawn ("nm-connection-editor"); }

/* ------------------------------------------------------------------ popup: build */
/* ------------------------------------------------------------------ Bluetooth devices
 * Live only while the list is open: one signal subscription, discovery for at most
 * BT_SCAN_S seconds. The pairing agent exists only while we pair a device the user
 * clicked, so nobody else can pair with this machine through it. */
#define BT_SCAN_S 30
#define BT_AGENT "/org/xfce/sysmenu/agent"

typedef struct { char *path, *name; const char *icon; gboolean connected, paired, input; int battery; } BtDev;
typedef struct { App *a; char *path; gboolean wait, done, pairing, input, full; int tries, polls; } BtOp;

static void bt_fetch (App *a);
static void bt_check (BtOp *op);
static gboolean bt_is_hid (const char *uuid);
static void bt_cut_off (App *a, const char *path);

static gboolean
bt_list_open (App *a)
{
    return a->popup && gtk_widget_get_visible (a->popup) && a->bt_rev &&
           gtk_revealer_get_reveal_child (GTK_REVEALER (a->bt_rev));
}

static void
bt_say (App *a, const char *txt)
{
    if (a->popup && a->bt_status) gtk_label_set_text (GTK_LABEL (a->bt_status), txt);
}

static void
bt_call (App *a, const char *path, const char *iface, const char *method, GVariant *par,
         int timeout, GAsyncReadyCallback cb, gpointer ud)
{
    g_dbus_connection_call (a->bt_conn, "org.bluez", path, iface, method, par, NULL,
                            G_DBUS_CALL_FLAGS_NONE, timeout, NULL, cb, ud);
}

static void
bt_scan_stop (App *a)
{
    a->bt_want_scan = FALSE;
    if (a->bt_scan_id) { g_source_remove (a->bt_scan_id); a->bt_scan_id = 0; }
    if (!a->bt_scanning) return;
    a->bt_scanning = FALSE;
    if (a->bt_conn) bt_call (a, "/org/bluez/hci0", "org.bluez.Adapter1", "StopDiscovery", NULL, -1, NULL, NULL);
}

static gboolean
bt_scan_timeout (gpointer ud)
{
    App *a = ud;
    a->bt_scan_id = 0;
    bt_scan_stop (a);
    if (!a->bt_busy) bt_say (a, "");
    return G_SOURCE_REMOVE;
}

/* Scans now, or as soon as the adapter reports it is powered (see on_bt_props). */
static void
bt_scan_start (App *a)
{
    if (!a->bt_conn || a->bt_scanning || a->bt_busy) return;
    if (!bt_powered (a)) { a->bt_want_scan = TRUE; bt_say (a, "Turning on…"); return; }
    a->bt_want_scan = FALSE;
    a->bt_scanning = TRUE;
    bt_call (a, "/org/bluez/hci0", "org.bluez.Adapter1", "StartDiscovery", NULL, -1, NULL, NULL);
    a->bt_scan_id = g_timeout_add_seconds (BT_SCAN_S, bt_scan_timeout, a);
    bt_say (a, "Searching… put the device in pairing mode");
}

static gboolean
bt_refresh_cb (gpointer ud)
{
    App *a = ud;
    a->bt_refresh_id = 0;
    bt_fetch (a);
    return G_SOURCE_REMOVE;
}

static void
on_bt_signal (GDBusConnection *c, const char *sender, const char *path, const char *iface,
              const char *sig, GVariant *par, gpointer ud)
{
    App *a = ud;
    if (!a->bt_refresh_id) a->bt_refresh_id = g_timeout_add (300, bt_refresh_cb, a);
}

static void
bt_list_stop (App *a)
{
    bt_scan_stop (a);
    if (a->bt_refresh_id) { g_source_remove (a->bt_refresh_id); a->bt_refresh_id = 0; }
    if (a->bt_sig_id && a->bt_conn) g_dbus_connection_signal_unsubscribe (a->bt_conn, a->bt_sig_id);
    a->bt_sig_id = 0;
    if (a->popup && a->bt_rev) gtk_revealer_set_reveal_child (GTK_REVEALER (a->bt_rev), FALSE);
}

/* The adapter was switched on/off (or came back) while the list is open. */
static void
bt_adapter_changed (App *a)
{
    if (!bt_list_open (a)) return;
    if (!bt_powered (a)) {
        if (a->bt_scan_id) { g_source_remove (a->bt_scan_id); a->bt_scan_id = 0; }
        a->bt_scanning = FALSE;
        if (!a->bt_want_scan) bt_say (a, "Bluetooth is off");
    } else if (a->bt_want_scan) {
        bt_scan_start (a);
    } else if (!strcmp (gtk_label_get_text (GTK_LABEL (a->bt_status)), "Bluetooth is off")) {
        bt_say (a, "");
    }
    if (!a->bt_refresh_id) a->bt_refresh_id = g_timeout_add (300, bt_refresh_cb, a);
}

/* ---- pairing agent ---- */
static const char bt_agent_xml[] =
    "<node><interface name='org.bluez.Agent1'>"
    "<method name='Release'/><method name='Cancel'/>"
    "<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
    "<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>"
    "<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
    "<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "</interface></node>";

static void
bt_agent_call (GDBusConnection *c, const char *sender, const char *path, const char *iface,
               const char *method, GVariant *par, GDBusMethodInvocation *inv, gpointer ud)
{
    App *a = ud;
    const char *dev = NULL;
    if (g_variant_n_children (par) > 0) g_variant_get_child (par, 0, "&o", &dev);
    if (dev && g_strcmp0 (dev, a->bt_busy)) {      /* not the device the user clicked */
        g_dbus_method_invocation_return_dbus_error (inv, "org.bluez.Error.Rejected", "Not requested");
        return;
    }
    const char *uuid = NULL;
    if (!strcmp (method, "AuthorizeService")) g_variant_get_child (par, 1, "&s", &uuid);
    if (uuid && bt_is_hid (uuid)) {                /* trusted keyboards never get here */
        g_dbus_method_invocation_return_dbus_error (inv, "org.bluez.Error.Rejected", "Input not allowed");
        return;
    }
    if (!strcmp (method, "RequestPinCode"))        /* old headsets: fixed PIN */
        g_dbus_method_invocation_return_value (inv, g_variant_new ("(s)", "0000"));
    else if (!strcmp (method, "RequestPasskey"))
        g_dbus_method_invocation_return_dbus_error (inv, "org.bluez.Error.Rejected", "No keyboard entry");
    else
        g_dbus_method_invocation_return_value (inv, NULL);
}

static void
bt_agent_off (App *a)
{
    if (!a->bt_agent_id) return;
    if (a->bt_conn) {
        bt_call (a, "/org/bluez", "org.bluez.AgentManager1", "UnregisterAgent",
                 g_variant_new ("(o)", BT_AGENT), -1, NULL, NULL);
        g_dbus_connection_unregister_object (a->bt_conn, a->bt_agent_id);
    }
    a->bt_agent_id = 0;
}

static void
bt_agent_on (App *a)
{
    static const GDBusInterfaceVTable vt = { bt_agent_call, NULL, NULL, { 0 } };
    if (a->bt_agent_id) return;
    GDBusNodeInfo *n = g_dbus_node_info_new_for_xml (bt_agent_xml, NULL);
    a->bt_agent_id = g_dbus_connection_register_object (a->bt_conn, BT_AGENT, n->interfaces[0], &vt, a, NULL, NULL);
    g_dbus_node_info_unref (n);
    bt_call (a, "/org/bluez", "org.bluez.AgentManager1", "RegisterAgent",
             g_variant_new ("(os)", BT_AGENT, "NoInputNoOutput"), -1, NULL, NULL);
}

/* ---- connect / pair one device ---- */
static void
bt_op_end (BtOp *op, const char *msg)
{
    App *a = op->a;
    if (!a->dead) {
        bt_agent_off (a);
        g_clear_pointer (&a->bt_busy, g_free);
        if (msg) bt_say (a, msg);
        if (bt_list_open (a)) bt_fetch (a);
    }
    app_unref (a);
    g_free (op->path);
    g_free (op);
}

static gboolean
bt_connect_again (gpointer ud)
{
    BtOp *op = ud;
    if (op->a->dead) bt_op_end (op, "");
    else bt_check (op);
    return G_SOURCE_REMOVE;
}

static void
bt_connected (GObject *src, GAsyncResult *res, gpointer ud)
{
    BtOp *op = ud;
    GError *err = NULL;
    GVariant *v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &err);
    if (v) g_variant_unref (v);
    char *e = err ? g_dbus_error_get_remote_error (err) : NULL;
    gboolean ok = !err || !g_strcmp0 (e, "org.bluez.Error.AlreadyConnected");
    g_free (e);
    g_clear_error (&err);
    if (ok && !op->a->dead) { op->done = TRUE; op->wait = TRUE; op->polls = 0; bt_check (op); return; }
    /* right after pairing the earbuds often connect by themselves or are still busy */
    if (!op->a->dead && ++op->tries < 3) { g_timeout_add (1500, bt_connect_again, op); return; }
    if (!op->a->dead && !op->input)                /* never leave a half-open, unchecked link */
        bt_call (op->a, op->path, "org.bluez.Device1", "Disconnect", NULL, -1, NULL, NULL);
    bt_op_end (op, "Couldn't connect. Is the device on and nearby?");
}

/* Classic and LE keyboard/mouse services */
static gboolean
bt_is_hid (const char *uuid)
{
    return !g_ascii_strncasecmp (uuid, "00001124-", 9) || !g_ascii_strncasecmp (uuid, "00001812-", 9);
}

static void
bt_set_trusted (App *a, const char *path, gboolean on)
{
    bt_call (a, path, "org.freedesktop.DBus.Properties", "Set",
             g_variant_new ("(ssv)", "org.bluez.Device1", "Trusted", g_variant_new_boolean (on)), -1, NULL, NULL);
}

static void
bt_cut_off (App *a, const char *path)
{
    bt_set_trusted (a, path, FALSE);
    bt_call (a, path, "org.bluez.Device1", "Disconnect", NULL, -1, NULL, NULL);
}

/* Input devices the user approved by clicking them as such, one "dev_XX_.." per line.
 * Kept on our side: name, icon and service list all come from the device itself. */
static char *
bt_allow_file (void)
{
    return g_build_filename (g_get_user_config_dir (), "sysmenu", "bluetooth-input", NULL);
}

static gboolean
bt_allowed (const char *path)
{
    char *f = bt_allow_file (), *txt = NULL;
    gboolean yes = FALSE;
    const char *id = strrchr (path, '/');
    if (id && g_file_get_contents (f, &txt, NULL, NULL)) {
        char **l = g_strsplit (txt, "\n", -1);
        yes = g_strv_contains ((const char *const *) l, id + 1);
        g_strfreev (l);
    }
    g_free (txt);
    g_free (f);
    return yes;
}

static void
bt_allow (const char *path, gboolean on)
{
    const char *id = strrchr (path, '/');
    if (!id || bt_allowed (path) == on) return;
    char *f = bt_allow_file (), *dir = g_path_get_dirname (f), *txt = NULL;
    GString *out = g_string_new (NULL);
    if (g_file_get_contents (f, &txt, NULL, NULL)) {
        char **l = g_strsplit (txt, "\n", -1);
        for (int i = 0; l[i]; i++)
            if (*l[i] && strcmp (l[i], id + 1)) g_string_append_printf (out, "%s\n", l[i]);
        g_strfreev (l);
    }
    if (on) g_string_append_printf (out, "%s\n", id + 1);
    g_mkdir_with_parents (dir, 0700);
    /* a revocation that cannot be written must not leave the old approval in force */
    if (!g_file_set_contents (f, out->str, -1, NULL) && !on && g_remove (f) != 0)
        g_warning ("sysmenu: cannot revoke Bluetooth input approval in %s", f);
    g_string_free (out, TRUE);
    g_free (txt);
    g_free (dir);
    g_free (f);
}

/* LE keyboards need no "trusted" mark to type and come back by themselves while they
 * are bonded, so an unapproved one loses its bond. */
static gboolean
bt_is_le_hid (const char *uuid)
{
    return !g_ascii_strncasecmp (uuid, "00001812-", 9);
}

/* Could not be removed: block it, so it cannot connect at all. */
static void
bt_removed (GObject *src, GAsyncResult *res, gpointer ud)
{
    char *path = ud;
    GVariant *v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, NULL);
    if (v) g_variant_unref (v);
    else
        g_dbus_connection_call (G_DBUS_CONNECTION (src), "org.bluez", path, "org.freedesktop.DBus.Properties", "Set",
                                g_variant_new ("(ssv)", "org.bluez.Device1", "Blocked", g_variant_new_boolean (TRUE)),
                                NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
    g_free (path);
}

/* A device belongs to the adapter in its own path: not always hci0 (USB dongles). */
static void
bt_remove_device (App *a, const char *path, gboolean block_on_failure)
{
    char *adapter = g_path_get_dirname (path);
    bt_call (a, adapter, "org.bluez.Adapter1", "RemoveDevice", g_variant_new ("(o)", path), -1,
             block_on_failure ? bt_removed : NULL, block_on_failure ? g_strdup (path) : NULL);
    g_free (adapter);
}

static void
bt_remove (App *a, const char *path)
{
    bt_allow (path, FALSE);
    bt_cut_off (a, path);
    bt_remove_device (a, path, TRUE);
}

static void
bt_drop_hid (App *a, const char *path)
{
    bt_call (a, path, "org.bluez.Device1", "DisconnectProfile",
             g_variant_new ("(s)", "00001124-0000-1000-8000-00805f9b34fb"), -1, NULL, NULL);
    bt_call (a, path, "org.bluez.Device1", "DisconnectProfile",
             g_variant_new ("(s)", "00001812-0000-1000-8000-00805f9b34fb"), -1, NULL, NULL);
}

/* Anyone can call a device "TWS", so keyboard services are only accepted from a device
 * the user saw and clicked as an input device. Everything else fails closed: until the
 * complete service list is known it gets audio only and is not trusted (an untrusted
 * device cannot reconnect or open services by itself); if keyboard services turn up
 * after a full connection, it is disconnected. */
static void
bt_checked (GObject *src, GAsyncResult *res, gpointer ud)
{
    BtOp *op = ud;
    App *a = op->a;
    GVariant *v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, NULL);
    if (a->dead || !v) {
        if (v) g_variant_unref (v);
        if (!a->dead && op->done && !op->input) bt_cut_off (a, op->path);     /* could not be checked */
        /* removed by the guard meanwhile: keep its explanation */
        gboolean told = !a->dead && a->bt_status &&
                        g_str_has_prefix (gtk_label_get_text (GTK_LABEL (a->bt_status)), "Disconnected:");
        bt_op_end (op, told ? NULL : "Couldn't connect. Is the device on and nearby?");
        return;
    }
    GVariant *d = g_variant_get_child_value (v, 0);
    gboolean hid = FALSE, le = FALSE, any = FALSE, resolved = FALSE, trusted = FALSE;
    const char *ic = NULL, *u;
    GVariantIter *it = NULL;
    g_variant_lookup (d, "ServicesResolved", "b", &resolved);
    g_variant_lookup (d, "Trusted", "b", &trusted);
    g_variant_lookup (d, "Icon", "&s", &ic);
    if (g_variant_lookup (d, "UUIDs", "as", &it)) {
        while (g_variant_iter_next (it, "&s", &u)) { any = TRUE; hid |= bt_is_hid (u); le |= bt_is_le_hid (u); }
        g_variant_iter_free (it);
    }
    gboolean input = op->input && ic && g_str_has_prefix (ic, "input-");
    g_variant_unref (d);
    g_variant_unref (v);

    /* also when it only turned into an input device after the click */
    gboolean fake = !input && (hid || (ic && g_str_has_prefix (ic, "input-")));
    if (!fake && op->wait && !resolved && ++op->polls < (op->done ? 33 : 12)) {    /* service list still arriving */
        g_timeout_add (300, bt_connect_again, op);
        return;
    }
    op->wait = FALSE;
    if (fake) bt_allow (op->path, FALSE);
    if (fake && le) {
        bt_remove (a, op->path);
        bt_op_end (op, "Refused: this device also claims to be a keyboard");
        return;
    }
    if (op->done) {
        const char *msg = "";
        if (fake) {
            if (op->full) {
                bt_cut_off (a, op->path);
                msg = "Disconnected: this device also claims to be a keyboard";
            } else {
                bt_set_trusted (a, op->path, FALSE);
                bt_drop_hid (a, op->path);
                msg = "Connected for audio only: it also claims to be a keyboard";
            }
        } else if (resolved && any) {
            bt_set_trusted (a, op->path, TRUE);    /* may reconnect by itself next time */
        } else if (op->full && !op->input) {
            bt_cut_off (a, op->path);              /* next click connects audio only */
            msg = "Disconnected: the device did not say what it can do. Click it again for audio only";
        }
        bt_op_end (op, msg);
        return;
    }
    if (fake) {                                    /* sent, and handled by BlueZ, before the connect below */
        bt_set_trusted (a, op->path, FALSE);
        bt_drop_hid (a, op->path);
    }
    /* the list is complete right after pairing; later, "trusted" records that it was checked */
    gboolean known = any && (op->pairing ? resolved : trusted);
    op->full = !fake && (known || input);
    if (op->full)
        bt_call (a, op->path, "org.bluez.Device1", "Connect", NULL, 40000, bt_connected, op);
    else
        bt_call (a, op->path, "org.bluez.Device1", "ConnectProfile",
                 g_variant_new ("(s)", "0000110b-0000-1000-8000-00805f9b34fb"), 40000, bt_connected, op);
}

static void
bt_check (BtOp *op)
{
    bt_call (op->a, op->path, "org.freedesktop.DBus.Properties", "GetAll",
             g_variant_new ("(s)", "org.bluez.Device1"), 5000, bt_checked, op);
}

/* Guard: a trusted device reconnects without us. Any trusted device with keyboard
 * services that the user never approved as input is cut off: checked when we start or
 * the adapter appears, and whenever a device connects or changes what it claims to be. */
static void
bt_guard_one (App *a, const char *path, GVariant *d)
{
    gboolean trusted = FALSE, con = FALSE, paired = FALSE, hid = FALSE, le = FALSE, blocked = FALSE;
    const char *u;
    GVariantIter *it = NULL;
    g_variant_lookup (d, "Trusted", "b", &trusted);
    g_variant_lookup (d, "Connected", "b", &con);
    g_variant_lookup (d, "Paired", "b", &paired);
    g_variant_lookup (d, "Blocked", "b", &blocked);
    if (blocked && !con) return;                   /* already dealt with */
    if (!paired && g_strcmp0 (path, a->bt_busy)) bt_allow (path, FALSE);    /* approval ends with the pairing */
    if (g_variant_lookup (d, "UUIDs", "as", &it)) {
        while (g_variant_iter_next (it, "&s", &u)) { hid |= bt_is_hid (u); le |= bt_is_le_hid (u); }
        g_variant_iter_free (it);
    }
    if (!hid || bt_allowed (path)) return;
    if (le && (trusted || con || paired)) bt_remove (a, path);
    else if (trusted) bt_cut_off (a, path);
    else return;      /* classic input needs "trusted" or our agent, which refuses it: audio may stay */
    bt_say (a, "Disconnected: a device also claimed to be a keyboard");
}

static void
bt_audited (GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GVariant *v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, NULL);
    if (v && !a->dead) {
        GVariantIter *objs = NULL;
        const char *path;
        GVariant *ifs;
        g_variant_get (v, "(a{oa{sa{sv}}})", &objs);
        while (g_variant_iter_next (objs, "{&o@a{sa{sv}}}", &path, &ifs)) {
            GVariant *d = g_variant_lookup_value (ifs, "org.bluez.Device1", G_VARIANT_TYPE_VARDICT);
            if (d) { bt_guard_one (a, path, d); g_variant_unref (d); }
            g_variant_unref (ifs);
        }
        g_variant_iter_free (objs);
    }
    if (v) g_variant_unref (v);
    a->bt_auditing = FALSE;
    if (a->bt_audit_again && !a->dead) { a->bt_audit_again = FALSE; bt_audit (a); }
    app_unref (a);
}

static void
bt_audit (App *a)
{
    if (!a->bt_conn) return;
    if (a->bt_auditing) { a->bt_audit_again = TRUE; return; }      /* one at a time, none lost */
    a->bt_auditing = TRUE;
    app_ref (a);
    bt_call (a, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL, 5000, bt_audited, a);
}

static void
on_bt_guard (GDBusConnection *c, const char *sender, const char *path, const char *iface,
             const char *sig, GVariant *par, gpointer ud)
{
    GVariant *ch = NULL;
    gboolean con = FALSE;
    g_variant_get_child (par, 1, "@a{sv}", &ch);
    GVariant *u = g_variant_lookup_value (ch, "UUIDs", NULL), *t = g_variant_lookup_value (ch, "Trusted", NULL);
    g_variant_lookup (ch, "Connected", "b", &con);
    if (u || t || con) bt_audit (ud);              /* not for signal strength, battery, ... */
    if (u) g_variant_unref (u);
    if (t) g_variant_unref (t);
    g_variant_unref (ch);
}

static void
bt_paired (GObject *src, GAsyncResult *res, gpointer ud)
{
    BtOp *op = ud;
    App *a = op->a;
    GError *err = NULL;
    GVariant *v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &err);
    if (v) g_variant_unref (v);
    char *e = err ? g_dbus_error_get_remote_error (err) : NULL;
    gboolean ok = !err || !g_strcmp0 (e, "org.bluez.Error.AlreadyExists");
    g_free (e);
    g_clear_error (&err);
    if (a->dead) { bt_op_end (op, ""); return; }
    if (!ok) bt_allow (op->path, FALSE);
    if (!ok) { bt_op_end (op, "Pairing failed. Put the device in pairing mode and try again"); return; }
    bt_say (a, "Connecting…");
    op->wait = TRUE;
    bt_check (op);
}

static void
on_bt_device (GtkButton *b, App *a)
{
    const char *path = g_object_get_data (G_OBJECT (b), "path");
    if (!a->bt_conn || a->bt_busy) return;
    if (GPOINTER_TO_INT (g_object_get_data (G_OBJECT (b), "connected"))) {
        bt_call (a, path, "org.bluez.Device1", "Disconnect", NULL, -1, NULL, NULL);
        return;
    }
    bt_scan_stop (a);                              /* searching makes connecting slow and flaky */
    BtOp *op = g_new0 (BtOp, 1);
    op->a = a;
    app_ref (a);
    op->path = g_strdup (path);
    op->input = GPOINTER_TO_INT (g_object_get_data (G_OBJECT (b), "input"));   /* as the user saw it */
    bt_allow (path, op->input);                    /* the latest click decides, old approvals do not linger */
    a->bt_busy = g_strdup (path);
    if (GPOINTER_TO_INT (g_object_get_data (G_OBJECT (b), "paired"))) {
        bt_say (a, "Connecting…");
        bt_check (op);
    } else {
        op->pairing = TRUE;
        bt_say (a, "Pairing…");
        bt_agent_on (a);
        bt_call (a, path, "org.bluez.Device1", "Pair", NULL, 60000, bt_paired, op);
    }
}

static void
on_bt_forget (GtkButton *b, App *a)
{
    if (!a->bt_conn || a->bt_busy) return;
    const char *path = g_object_get_data (G_OBJECT (b), "path");
    bt_allow (path, FALSE);
    bt_remove_device (a, path, FALSE);
}

/* ---- list ---- */
static void
bt_dev_free (gpointer p)
{
    BtDev *d = p;
    g_free (d->path);
    g_free (d->name);
    g_free (d);
}

static int
bt_dev_cmp (gconstpointer x, gconstpointer y)
{
    const BtDev *p = *(BtDev *const *) x, *q = *(BtDev *const *) y;
    if (p->connected != q->connected) return q->connected - p->connected;
    if (p->paired != q->paired) return q->paired - p->paired;
    int r = g_utf8_collate (p->name, q->name);
    return r ? r : strcmp (p->path, q->path);
}

static const char *
bt_dev_icon (const char *s)
{
    if (!s) return "bluetooth-active-symbolic";
    if (g_str_has_prefix (s, "audio")) return "audio-headphones-symbolic";
    if (!strcmp (s, "phone")) return "phone-symbolic";
    if (!strcmp (s, "computer")) return "computer-symbolic";
    if (!strcmp (s, "input-mouse")) return "input-mouse-symbolic";
    if (!strcmp (s, "input-keyboard")) return "input-keyboard-symbolic";
    if (!strcmp (s, "input-gaming")) return "input-gaming-symbolic";
    return "bluetooth-active-symbolic";
}

static void
bt_fill (App *a, GPtrArray *devs)
{
    GList *kids = gtk_container_get_children (GTK_CONTAINER (a->bt_list));
    for (GList *l = kids; l; l = l->next) gtk_widget_destroy (l->data);
    g_list_free (kids);
    for (guint i = 0; i < devs->len && i < 25; i++) {
        BtDev *d = g_ptr_array_index (devs, i);
        GtkWidget *line = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
        GtkWidget *b = gtk_button_new ();
        GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_pack_start (GTK_BOX (row), icon (d->icon, 16), FALSE, FALSE, 0);
        GtkWidget *l = gtk_label_new (d->name);
        gtk_label_set_xalign (GTK_LABEL (l), 0);
        gtk_label_set_ellipsize (GTK_LABEL (l), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start (GTK_BOX (row), l, TRUE, TRUE, 0);
        if (d->connected) {
            gtk_box_pack_end (GTK_BOX (row), icon ("object-select-symbolic", 16), FALSE, FALSE, 0);
            if (d->battery >= 0) {
                char *t = g_strdup_printf ("%d%%", d->battery);
                GtkWidget *p = gtk_label_new (t);
                add_class (p, "sm-dim");
                gtk_box_pack_end (GTK_BOX (row), p, FALSE, FALSE, 0);
                g_free (t);
            }
        }
        gtk_container_add (GTK_CONTAINER (b), row);
        gtk_widget_set_tooltip_text (b, d->connected ? "Disconnect" : d->paired ? "Connect" : "Pair and connect");
        if (!d->paired && strstr (d->path, "/dev_")) {      /* address: tells same-named devices apart */
            char *addr = g_strdelimit (g_strdup (strstr (d->path, "/dev_") + 5), "_", ':');
            char *t = g_strdup_printf ("Pair and connect\n%s", addr);
            gtk_widget_set_tooltip_text (b, t);
            g_free (addr);
            g_free (t);
        }
        g_object_set_data_full (G_OBJECT (b), "path", g_strdup (d->path), g_free);
        g_object_set_data (G_OBJECT (b), "connected", GINT_TO_POINTER (d->connected));
        g_object_set_data (G_OBJECT (b), "paired", GINT_TO_POINTER (d->paired));
        g_object_set_data (G_OBJECT (b), "input", GINT_TO_POINTER (d->input));
        g_signal_connect (b, "clicked", G_CALLBACK (on_bt_device), a);
        gtk_box_pack_start (GTK_BOX (line), b, TRUE, TRUE, 0);
        if (d->paired) {
            GtkWidget *f = gtk_button_new ();
            gtk_container_add (GTK_CONTAINER (f), icon ("user-trash-symbolic", 16));
            gtk_widget_set_tooltip_text (f, "Forget this device");
            g_object_set_data_full (G_OBJECT (f), "path", g_strdup (d->path), g_free);
            g_signal_connect (f, "clicked", G_CALLBACK (on_bt_forget), a);
            gtk_box_pack_end (GTK_BOX (line), f, FALSE, FALSE, 0);
        }
        gtk_container_add (GTK_CONTAINER (a->bt_list), line);
    }
    if (!devs->len) {
        GtkWidget *l = gtk_label_new ("No devices yet");
        add_class (l, "sm-dim");
        gtk_container_add (GTK_CONTAINER (a->bt_list), l);
    }
    gtk_widget_show_all (a->bt_list);
    relayout_later (a);
}

static void
bt_fetched (GObject *src, GAsyncResult *res, gpointer ud)
{
    App *a = ud;
    GVariant *v = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, NULL);
    if (a->dead || !bt_list_open (a)) {
        if (v) g_variant_unref (v);
        app_unref (a);
        return;
    }
    GPtrArray *devs = g_ptr_array_new_with_free_func (bt_dev_free);
    GVariantIter *objs = NULL;
    const char *path;
    GVariant *ifs;
    if (v) {
        g_variant_get (v, "(a{oa{sa{sv}}})", &objs);
        while (g_variant_iter_next (objs, "{&o@a{sa{sv}}}", &path, &ifs)) {
            GVariant *d = g_variant_lookup_value (ifs, "org.bluez.Device1", G_VARIANT_TYPE_VARDICT);
            GVariant *bat = g_variant_lookup_value (ifs, "org.bluez.Battery1", G_VARIANT_TYPE_VARDICT);
            if (d) {
                gboolean con = FALSE, pair = FALSE;
                const char *name = NULL, *alias = NULL, *ic = NULL;
                guchar pct = 0;
                g_variant_lookup (d, "Connected", "b", &con);
                g_variant_lookup (d, "Paired", "b", &pair);
                g_variant_lookup (d, "Name", "&s", &name);
                g_variant_lookup (d, "Alias", "&s", &alias);
                g_variant_lookup (d, "Icon", "&s", &ic);
                if (name || pair) {                /* nameless strangers are noise */
                    BtDev *e = g_new0 (BtDev, 1);
                    e->path = g_strdup (path);
                    e->name = g_strdup (alias ? alias : name ? name : "?");
                    e->icon = bt_dev_icon (ic);
                    e->input = g_str_has_prefix (e->icon, "input-");
                    e->connected = con;
                    e->paired = pair;
                    e->battery = bat && g_variant_lookup (bat, "Percentage", "y", &pct) ? pct : -1;
                    g_ptr_array_add (devs, e);
                }
                g_variant_unref (d);
            }
            if (bat) g_variant_unref (bat);
            g_variant_unref (ifs);
        }
        g_variant_iter_free (objs);
        g_variant_unref (v);
    }
    g_ptr_array_sort (devs, bt_dev_cmp);

    /* Rebuild only when something visible changed: signal strength updates arrive all
     * the time and must not destroy the row under the pointer in mid-click. */
    GString *key = g_string_new (NULL);
    for (guint i = 0; i < devs->len; i++) {
        BtDev *d = g_ptr_array_index (devs, i);
        g_string_append_printf (key, "%s|%s|%s|%d%d|%d\n", d->path, d->name, d->icon, d->connected, d->paired, d->battery);
    }
    if (g_strcmp0 (key->str, g_object_get_data (G_OBJECT (a->bt_list), "key"))) {
        bt_fill (a, devs);
        g_object_set_data_full (G_OBJECT (a->bt_list), "key", g_strdup (key->str), g_free);
    }
    g_string_free (key, TRUE);
    g_ptr_array_unref (devs);
    app_unref (a);
}

static void
bt_fetch (App *a)
{
    if (!a->bt_conn || !bt_list_open (a)) return;
    app_ref (a);
    bt_call (a, "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL, 5000, bt_fetched, a);
}

static void
on_bt_rescan (GtkButton *b, App *a)
{
    bt_scan_start (a);
}

static void
on_bt_arrow (GtkButton *b, App *a)
{
    if (bt_list_open (a)) { bt_list_stop (a); relayout_later (a); return; }
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->power_rev), FALSE);
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->wifi_rev), FALSE);
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->bt_rev), TRUE);
    bt_say (a, a->bt_busy ? "Connecting…" : "");
    if (a->bt_conn && !a->bt_sig_id)
        a->bt_sig_id = g_dbus_connection_signal_subscribe (a->bt_conn, "org.bluez", NULL, NULL, NULL, NULL,
                                                           G_DBUS_SIGNAL_FLAGS_NONE, on_bt_signal, a, NULL);
    bt_fetch (a);
    if (!bt_powered (a)) on_bt_toggle (NULL, a);   /* opening the list means: I want Bluetooth */
    bt_scan_start (a);
    relayout_later (a);
}

static GtkWidget *
round_button (const char *icon_name, const char *tip, GCallback cb, App *a, GtkWidget **img_out)
{
    GtkWidget *b = gtk_button_new ();
    GtkWidget *img = icon (icon_name, 16);
    gtk_container_add (GTK_CONTAINER (b), img);
    add_class (b, "sm-round");
    gtk_widget_set_tooltip_text (b, tip);
    gtk_widget_set_valign (b, GTK_ALIGN_CENTER);
    if (cb) g_signal_connect (b, "clicked", cb, a);
    if (img_out) *img_out = img;
    return b;
}

static GtkWidget *
make_tile (const char *icon_name, const char *title, GCallback on_main, GCallback on_arrow, App *a)
{
    Tile *t = g_new0 (Tile, 1);
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    add_class (box, "sm-tile");
    t->main = gtk_button_new ();
    GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_start (row, 10);
    t->icon = icon (icon_name, 16);
    gtk_box_pack_start (GTK_BOX (row), t->icon, FALSE, FALSE, 0);
    GtkWidget *v = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign (v, GTK_ALIGN_CENTER);
    t->title = gtk_label_new (title);
    t->sub = gtk_label_new ("");
    gtk_label_set_xalign (GTK_LABEL (t->title), 0);
    gtk_label_set_xalign (GTK_LABEL (t->sub), 0);
    gtk_label_set_ellipsize (GTK_LABEL (t->sub), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (t->sub), 12);
    gtk_label_set_ellipsize (GTK_LABEL (t->title), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars (GTK_LABEL (t->title), 13);
    add_class (t->title, "sm-tile-title");
    add_class (t->sub, "sm-tile-sub");
    gtk_box_pack_start (GTK_BOX (v), t->title, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (v), t->sub, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (row), v, TRUE, TRUE, 0);
    gtk_container_add (GTK_CONTAINER (t->main), row);
    g_signal_connect (t->main, "clicked", on_main, a);
    gtk_box_pack_start (GTK_BOX (box), t->main, TRUE, TRUE, 0);
    if (on_arrow) {
        GtkWidget *arrow = gtk_button_new ();
        add_class (arrow, "sm-arrow");
        gtk_container_add (GTK_CONTAINER (arrow), icon ("go-next-symbolic", 16));
        gtk_widget_set_tooltip_text (arrow, strcmp (title, "Bluetooth") ? "Networks" : "Devices");
        g_signal_connect (arrow, "clicked", on_arrow, a);
        gtk_box_pack_end (GTK_BOX (box), arrow, FALSE, FALSE, 0);
    }
    t->box = box;
    g_object_set_data_full (G_OBJECT (box), "tile", t, g_free);
    return box;
}

static gboolean
popup_draw (GtkWidget *w, cairo_t *cr, App *a)
{
    cairo_set_operator (cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba (cr, 0, 0, 0, 0);
    cairo_paint (cr);
    cairo_set_operator (cr, CAIRO_OPERATOR_OVER);
    return FALSE;
}

static void
popup_place (App *a)
{
    if (!a->popup) return;
    gint x, y, w, h;
    gtk_window_get_size (GTK_WINDOW (a->popup), &w, &h);
    xfce_panel_plugin_position_widget (a->plugin, a->popup, a->button, &x, &y);
    GdkDisplay *d = gtk_widget_get_display (a->button);
    GdkWindow *bw = gtk_widget_get_window (a->button);
    GdkMonitor *m = bw ? gdk_display_get_monitor_at_window (d, bw) : NULL;
    if (!m) m = gdk_display_get_primary_monitor (d);
    if (!m) m = gdk_display_get_monitor (d, 0);
    GdkRectangle g;
    if (m) {
        gdk_monitor_get_geometry (m, &g);
    } else {
        g.x = 0; g.y = 0;
        g.width = gdk_screen_width ();
        g.height = gdk_screen_height ();
    }
    x = CLAMP (x, g.x + 4, g.x + g.width - w - 4);
    gtk_window_move (GTK_WINDOW (a->popup), x, y);
}

static void
on_panel_alloc (GtkWidget *w, GdkRectangle *al, App *a)
{
    GtkAllocation p;
    gtk_widget_get_allocation (a->panel, &p);
    set_blur (a->popup, p.x, p.y, p.width, p.height, BLUR_RADIUS);
}

static guint place_id;

static gboolean
place_idle (gpointer ud)
{
    place_id = 0;
    popup_place (ud);
    return G_SOURCE_REMOVE;
}

static void
popup_place_later (App *a)
{
    if (!place_id) place_id = g_idle_add (place_idle, a);
}

static void
relayout_later (App *a)
{
    if (a->popup) gtk_widget_queue_resize (a->popup);
}

static gboolean
on_popup_button (GtkWidget *w, GdkEventButton *ev, App *a)
{
    gint wx, wy, ww, wh;
    gtk_window_get_position (GTK_WINDOW (w), &wx, &wy);
    gtk_window_get_size (GTK_WINDOW (w), &ww, &wh);
    if (ev->x_root < wx || ev->x_root >= wx + ww || ev->y_root < wy || ev->y_root >= wy + wh) {
        popup_close (a);
        return TRUE;
    }
    return FALSE;
}

static gboolean
on_popup_key (GtkWidget *w, GdkEventKey *ev, App *a)
{
    if (ev->keyval == GDK_KEY_Escape) {
        popup_close (a);
        return TRUE;
    }
    return FALSE;
}

static gboolean
on_grab_broken (GtkWidget *w, GdkEvent *ev, App *a)
{
    popup_close (a);
    return FALSE;
}

static void
build_popup (App *a)
{
    GtkWidget *win = gtk_window_new (GTK_WINDOW_POPUP);
    a->popup = win;
    gtk_window_set_type_hint (GTK_WINDOW (win), GDK_WINDOW_TYPE_HINT_DROPDOWN_MENU);
    gtk_window_set_resizable (GTK_WINDOW (win), FALSE);   /* size follows the content */
    g_signal_connect_swapped (win, "size-allocate", G_CALLBACK (popup_place_later), a);
    gtk_widget_set_app_paintable (win, TRUE);
    GdkVisual *vis = gdk_screen_get_rgba_visual (gtk_widget_get_screen (win));
    if (vis) gtk_widget_set_visual (win, vis);
    gtk_widget_add_events (win, GDK_BUTTON_PRESS_MASK | GDK_KEY_PRESS_MASK);
    g_signal_connect (win, "draw", G_CALLBACK (popup_draw), a);
    g_signal_connect (win, "button-press-event", G_CALLBACK (on_popup_button), a);
    g_signal_connect (win, "key-press-event", G_CALLBACK (on_popup_key), a);
    g_signal_connect (win, "grab-broken-event", G_CALLBACK (on_grab_broken), a);

    GtkWidget *outer = gtk_box_new (GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start (outer, 4);
    gtk_widget_set_margin_end (outer, 4);
    gtk_widget_set_margin_top (outer, 6);
    gtk_widget_set_margin_bottom (outer, 8);
    gtk_container_add (GTK_CONTAINER (win), outer);

    GtkWidget *panel = gtk_box_new (GTK_ORIENTATION_VERTICAL, 12);
    a->panel = panel;
    add_class (panel, "sm-panel");
    gtk_widget_set_size_request (panel, POPUP_WIDTH, -1);
    gtk_container_add (GTK_CONTAINER (outer), panel);
    g_signal_connect (panel, "size-allocate", G_CALLBACK (on_panel_alloc), a);

    /* row 1 */
    GtkWidget *top = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *bat = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start (bat, 6);
    a->bat_img = icon ("battery-full-symbolic", 16);
    a->bat_lbl = gtk_label_new ("");
    add_class (a->bat_lbl, "sm-battery");
    gtk_box_pack_start (GTK_BOX (bat), a->bat_img, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (bat), a->bat_lbl, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (top), bat, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (top), gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0), TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (top), round_button ("camera-photo-symbolic", "Take a screenshot", G_CALLBACK (on_screenshot), a, NULL), FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (top), round_button ("emblem-system-symbolic", "Settings", G_CALLBACK (on_settings), a, NULL), FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (top), round_button ("system-lock-screen-symbolic", "Lock", G_CALLBACK (on_lock), a, NULL), FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (top), round_button ("system-shutdown-symbolic", "Power off / Log out", G_CALLBACK (on_power), a, NULL), FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (panel), top, FALSE, FALSE, 0);

    /* power menu */
    a->power_rev = gtk_revealer_new ();
    gtk_revealer_set_transition_type (GTK_REVEALER (a->power_rev), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    GtkWidget *plist = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
    add_class (plist, "sm-list");
    const char *picons[4] = { "media-playback-pause-symbolic", "view-refresh-symbolic",
                              "system-shutdown-symbolic", "system-log-out-symbolic" };
    for (int i = 0; i < 4; i++) {
        GtkWidget *b = gtk_button_new ();
        GtkWidget *row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_box_pack_start (GTK_BOX (row), icon (picons[i], 16), FALSE, FALSE, 0);
        a->power_lbl[i] = gtk_label_new (POWER_LABEL[i]);
        gtk_label_set_xalign (GTK_LABEL (a->power_lbl[i]), 0);
        gtk_box_pack_start (GTK_BOX (row), a->power_lbl[i], TRUE, TRUE, 0);
        gtk_container_add (GTK_CONTAINER (b), row);
        g_object_set_data (G_OBJECT (b), "idx", GINT_TO_POINTER (i));
        g_signal_connect (b, "clicked", G_CALLBACK (on_power_item), a);
        gtk_container_add (GTK_CONTAINER (plist), b);
    }
    gtk_container_add (GTK_CONTAINER (a->power_rev), plist);
    gtk_box_pack_start (GTK_BOX (panel), a->power_rev, FALSE, FALSE, 0);

    /* volume */
    GtkWidget *vrow = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start (GTK_BOX (vrow), round_button ("audio-volume-high-symbolic", "Mute", G_CALLBACK (on_mute), a, &a->vol_btn_img), FALSE, FALSE, 0);
    a->vol_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value (GTK_SCALE (a->vol_scale), FALSE);
    g_signal_connect (a->vol_scale, "value-changed", G_CALLBACK (on_volume), a);
    gtk_box_pack_start (GTK_BOX (vrow), a->vol_scale, TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (panel), vrow, FALSE, FALSE, 0);

    /* brightness */
    a->br_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *bb = round_button ("display-brightness-symbolic", "Brightness", NULL, a, NULL);
    gtk_widget_set_sensitive (bb, FALSE);
    gtk_box_pack_start (GTK_BOX (a->br_row), bb, FALSE, FALSE, 0);
    a->br_scale = gtk_scale_new_with_range (GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value (GTK_SCALE (a->br_scale), FALSE);
    g_signal_connect (a->br_scale, "value-changed", G_CALLBACK (on_brightness), a);
    gtk_box_pack_start (GTK_BOX (a->br_row), a->br_scale, TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (panel), a->br_row, FALSE, FALSE, 0);

    /* workspaces */
    GtkWidget *wrow = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *wico = round_button ("view-grid-symbolic", "Workspaces", NULL, a, NULL);
    gtk_widget_set_sensitive (wico, FALSE);
    gtk_box_pack_start (GTK_BOX (wrow), wico, FALSE, FALSE, 0);
    GtkWidget *wl = gtk_label_new ("Workspaces");
    gtk_label_set_xalign (GTK_LABEL (wl), 0);
    add_class (wl, "sm-tile-title");
    gtk_box_pack_start (GTK_BOX (wrow), wl, TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (wrow), round_button ("list-remove-symbolic", "Remove a workspace", G_CALLBACK (on_ws_minus), a, NULL), FALSE, FALSE, 0);
    a->ws_count = gtk_label_new ("");
    add_class (a->ws_count, "sm-tile-title");
    gtk_widget_set_size_request (a->ws_count, 22, -1);
    gtk_box_pack_start (GTK_BOX (wrow), a->ws_count, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (wrow), round_button ("list-add-symbolic", "Add a workspace", G_CALLBACK (on_ws_plus), a, NULL), FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (panel), wrow, FALSE, FALSE, 0);

    /* tiles */
    GtkWidget *grid = gtk_grid_new ();
    gtk_grid_set_column_spacing (GTK_GRID (grid), 10);
    gtk_grid_set_row_spacing (GTK_GRID (grid), 10);
    gtk_grid_set_column_homogeneous (GTK_GRID (grid), TRUE);
    a->t_wifi = make_tile ("network-wireless-signal-excellent-symbolic", "Wi-Fi", G_CALLBACK (on_wifi_toggle), G_CALLBACK (on_wifi_arrow), a);
    a->t_bt = make_tile ("bluetooth-active-symbolic", "Bluetooth", G_CALLBACK (on_bt_toggle), G_CALLBACK (on_bt_arrow), a);
    a->t_dnd = make_tile ("notifications-disabled-symbolic", "Do Not Disturb", G_CALLBACK (on_dnd_toggle), NULL, a);
    a->t_air = make_tile ("airplane-mode-symbolic", "Airplane Mode", G_CALLBACK (on_air_toggle), NULL, a);
    gtk_grid_attach (GTK_GRID (grid), a->t_wifi, 0, 0, 1, 1);
    gtk_grid_attach (GTK_GRID (grid), a->t_bt, 1, 0, 1, 1);
    gtk_grid_attach (GTK_GRID (grid), a->t_dnd, 0, 1, 1, 1);
    gtk_grid_attach (GTK_GRID (grid), a->t_air, 1, 1, 1, 1);
    a->t_mode = make_tile (mode_icon (a), "Battery Saver", G_CALLBACK (on_mode_toggle), NULL, a);
    gtk_grid_attach (GTK_GRID (grid), a->t_mode, 0, 2, 2, 1);
    gtk_box_pack_start (GTK_BOX (panel), grid, FALSE, FALSE, 0);

    /* Wi-Fi list */
    a->wifi_rev = gtk_revealer_new ();
    gtk_revealer_set_transition_type (GTK_REVEALER (a->wifi_rev), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    GtkWidget *wbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
    add_class (wbox, "sm-list");
    GtkWidget *head = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    GtkWidget *ht = gtk_label_new ("Wi-Fi Networks");
    gtk_label_set_xalign (GTK_LABEL (ht), 0);
    add_class (ht, "sm-list-title");
    gtk_box_pack_start (GTK_BOX (head), ht, TRUE, TRUE, 0);
    GtkWidget *rs = gtk_button_new ();
    gtk_container_add (GTK_CONTAINER (rs), icon ("view-refresh-symbolic", 16));
    gtk_widget_set_tooltip_text (rs, "Scan again");
    g_signal_connect (rs, "clicked", G_CALLBACK (on_rescan), a);
    gtk_box_pack_end (GTK_BOX (head), rs, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (wbox), head, FALSE, FALSE, 0);
    GtkWidget *sw = gtk_scrolled_window_new (NULL, NULL);
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (sw), 250);
    gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (sw), TRUE);
    a->net_list = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
    gtk_container_add (GTK_CONTAINER (sw), a->net_list);
    gtk_box_pack_start (GTK_BOX (wbox), sw, FALSE, FALSE, 0);
    a->pw_box = gtk_box_new (GTK_ORIENTATION_VERTICAL, 6);
    a->user_entry = gtk_entry_new ();
    g_signal_connect (a->user_entry, "activate", G_CALLBACK (on_user_enter), a);
    gtk_box_pack_start (GTK_BOX (a->pw_box), a->user_entry, FALSE, FALSE, 0);
    GtkWidget *pw_row = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 6);
    a->pw_entry = gtk_entry_new ();
    gtk_entry_set_visibility (GTK_ENTRY (a->pw_entry), FALSE);
    g_signal_connect (a->pw_entry, "activate", G_CALLBACK (on_password), a);
    GtkWidget *pok = gtk_button_new_with_label ("Connect");
    g_signal_connect (pok, "clicked", G_CALLBACK (on_password), a);
    gtk_box_pack_start (GTK_BOX (pw_row), a->pw_entry, TRUE, TRUE, 0);
    gtk_box_pack_start (GTK_BOX (pw_row), pok, FALSE, FALSE, 0);
    gtk_widget_show_all (pw_row);
    gtk_box_pack_start (GTK_BOX (a->pw_box), pw_row, FALSE, FALSE, 0);
    gtk_widget_set_no_show_all (a->pw_box, TRUE);
    gtk_box_pack_start (GTK_BOX (wbox), a->pw_box, FALSE, FALSE, 0);
    a->net_status = gtk_label_new ("");
    gtk_label_set_xalign (GTK_LABEL (a->net_status), 0);
    gtk_label_set_line_wrap (GTK_LABEL (a->net_status), TRUE);
    add_class (a->net_status, "sm-dim");
    gtk_box_pack_start (GTK_BOX (wbox), a->net_status, FALSE, FALSE, 0);
    GtkWidget *more = gtk_button_new ();
    GtkWidget *ml = gtk_label_new ("Network Settings…");
    gtk_label_set_xalign (GTK_LABEL (ml), 0);
    gtk_container_add (GTK_CONTAINER (more), ml);
    g_signal_connect (more, "clicked", G_CALLBACK (on_net_settings), a);
    gtk_box_pack_start (GTK_BOX (wbox), more, FALSE, FALSE, 0);
    gtk_container_add (GTK_CONTAINER (a->wifi_rev), wbox);
    gtk_box_pack_start (GTK_BOX (panel), a->wifi_rev, FALSE, FALSE, 0);

    /* Bluetooth list */
    a->bt_rev = gtk_revealer_new ();
    gtk_revealer_set_transition_type (GTK_REVEALER (a->bt_rev), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
    GtkWidget *bbox = gtk_box_new (GTK_ORIENTATION_VERTICAL, 2);
    add_class (bbox, "sm-list");
    head = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 0);
    ht = gtk_label_new ("Bluetooth Devices");
    gtk_label_set_xalign (GTK_LABEL (ht), 0);
    add_class (ht, "sm-list-title");
    gtk_box_pack_start (GTK_BOX (head), ht, TRUE, TRUE, 0);
    rs = gtk_button_new ();
    gtk_container_add (GTK_CONTAINER (rs), icon ("view-refresh-symbolic", 16));
    gtk_widget_set_tooltip_text (rs, "Search again");
    g_signal_connect (rs, "clicked", G_CALLBACK (on_bt_rescan), a);
    gtk_box_pack_end (GTK_BOX (head), rs, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (bbox), head, FALSE, FALSE, 0);
    sw = gtk_scrolled_window_new (NULL, NULL);
    gtk_scrolled_window_set_policy (GTK_SCROLLED_WINDOW (sw), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_max_content_height (GTK_SCROLLED_WINDOW (sw), 250);
    gtk_scrolled_window_set_propagate_natural_height (GTK_SCROLLED_WINDOW (sw), TRUE);
    a->bt_list = gtk_box_new (GTK_ORIENTATION_VERTICAL, 1);
    gtk_container_add (GTK_CONTAINER (sw), a->bt_list);
    gtk_box_pack_start (GTK_BOX (bbox), sw, FALSE, FALSE, 0);
    a->bt_status = gtk_label_new ("");
    gtk_label_set_xalign (GTK_LABEL (a->bt_status), 0);
    gtk_label_set_line_wrap (GTK_LABEL (a->bt_status), TRUE);
    gtk_label_set_max_width_chars (GTK_LABEL (a->bt_status), 36);
    add_class (a->bt_status, "sm-dim");
    gtk_box_pack_start (GTK_BOX (bbox), a->bt_status, FALSE, FALSE, 4);
    gtk_container_add (GTK_CONTAINER (a->bt_rev), bbox);
    gtk_box_pack_start (GTK_BOX (panel), a->bt_rev, FALSE, FALSE, 0);

    gtk_widget_show_all (outer);
}

/* ------------------------------------------------------------------ open / close */
static gboolean
grab_attempt (App *a)
{
    GdkWindow *gw = a->popup ? gtk_widget_get_window (a->popup) : NULL;
    if (!gw) return FALSE;
    GdkSeat *seat = gdk_display_get_default_seat (gdk_window_get_display (gw));
    if (!seat) return FALSE;
    return gdk_seat_grab (seat, gw, GDK_SEAT_CAPABILITY_ALL, TRUE, NULL, NULL, NULL, NULL) == GDK_GRAB_SUCCESS;
}

/* Retry without blocking the panel main loop; a failed grab closes the popup. */
static gboolean
grab_retry (gpointer ud)
{
    App *a = ud;
    a->grab_timer = 0;
    if (!a->popup || !gtk_widget_get_visible (a->popup)) return G_SOURCE_REMOVE;
    if (grab_attempt (a)) return G_SOURCE_REMOVE;
    if (++a->grab_tries >= 20) { popup_close (a); return G_SOURCE_REMOVE; }
    a->grab_timer = g_timeout_add (20, grab_retry, a);
    return G_SOURCE_REMOVE;
}

static void
popup_open (App *a)
{
    if (!a->popup) build_popup (a);
    reset_confirm (a);
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->power_rev), FALSE);
    gtk_revealer_set_reveal_child (GTK_REVEALER (a->wifi_rev), FALSE);
    gtk_widget_hide (a->pw_box);
    gtk_label_set_text (GTK_LABEL (a->net_status), "");
    int br = backlight_read (a);
    gtk_widget_set_visible (a->br_row, br >= 0);
    if (br >= 0) {
        a->updating = TRUE;
        gtk_range_set_value (GTK_RANGE (a->br_scale), br);
        a->updating = FALSE;
    }
    sync_popup (a);
    ws_refresh (a);
    gtk_widget_set_has_tooltip (a->button, FALSE);
    popup_place (a);
    gtk_widget_show (a->popup);
    popup_place (a);

    a->grab_tries = 0;
    if (!grab_attempt (a)) {
        if (a->grab_timer) g_source_remove (a->grab_timer);
        a->grab_timer = g_timeout_add (20, grab_retry, a);
    }
    if (a->bl_name && !a->br_timer) a->br_timer = g_timeout_add (300, backlight_poll, a);
    xfce_panel_plugin_block_autohide (a->plugin, TRUE);
}

static void
popup_close (App *a)
{
    if (!a->popup || !gtk_widget_get_visible (a->popup)) return;
    if (a->grab_timer) { g_source_remove (a->grab_timer); a->grab_timer = 0; }
    gdk_seat_ungrab (gdk_display_get_default_seat (gtk_widget_get_display (a->popup)));
    bt_list_stop (a);
    gtk_widget_hide (a->popup);
    gtk_widget_set_has_tooltip (a->button, TRUE);
    if (a->br_timer) { g_source_remove (a->br_timer); a->br_timer = 0; }
    g_signal_handlers_block_matched (a->button, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, a);
    gtk_toggle_button_set_active (GTK_TOGGLE_BUTTON (a->button), FALSE);
    g_signal_handlers_unblock_matched (a->button, G_SIGNAL_MATCH_DATA, 0, 0, NULL, NULL, a);
    xfce_panel_plugin_block_autohide (a->plugin, FALSE);
}

static void
on_button_toggled (GtkToggleButton *b, App *a)
{
    if (gtk_toggle_button_get_active (b)) popup_open (a);
    else popup_close (a);
}

/* ------------------------------------------------------------------ plugin */
static void
on_dnd_changed (XfconfChannel *c, const char *prop, const GValue *v, App *a)
{
    update_indicators (a);
}

static void
on_bat_notify (GObject *o, GParamSpec *p, App *a)
{
    update_indicators (a);
}

static void
on_theme (GtkSettings *s, GParamSpec *p, App *a)
{
    apply_theme (a);
}

static gboolean
on_size_changed (XfcePanelPlugin *plugin, gint size, App *a)
{
    return TRUE;
}

static void
plugin_free (XfcePanelPlugin *plugin, App *a)
{
    if (a->dead) return;
    a->dead = TRUE;
    if (a->cancel) g_cancellable_cancel (a->cancel);

    /* every shared/global object that may still call back into the App */
    if (gtk_settings_get_default ())
        g_signal_handlers_disconnect_by_data (gtk_settings_get_default (), a);
    if (a->screen) g_signal_handlers_disconnect_by_data (a->screen, a);
    if (a->notifyd) g_signal_handlers_disconnect_by_data (a->notifyd, a);
    if (a->nm) g_signal_handlers_disconnect_by_data (a->nm, a);
    if (a->wifi) g_signal_handlers_disconnect_by_data (a->wifi, a);
    if (a->ap && a->ap_strength_id) {
        g_signal_handler_disconnect (a->ap, a->ap_strength_id);
        a->ap_strength_id = 0;
    }
    if (a->bat) g_signal_handlers_disconnect_by_data (a->bat, a);
    if (a->bt) g_signal_handlers_disconnect_by_data (a->bt, a);
    if (a->bt_on_id) { g_source_remove (a->bt_on_id); a->bt_on_id = 0; }
    bt_list_stop (a);
    bt_agent_off (a);
    if (a->bt_guard_id) { g_dbus_connection_signal_unsubscribe (a->bt_conn, a->bt_guard_id); a->bt_guard_id = 0; }
    if (a->bt_sub) { g_dbus_connection_signal_unsubscribe (a->bt_conn, a->bt_sub); a->bt_sub = 0; }
    g_clear_object (&a->bt_conn);
    if (a->mode_mon) {
        g_signal_handlers_disconnect_by_data (a->mode_mon, a);
        g_file_monitor_cancel (a->mode_mon);
        g_clear_object (&a->mode_mon);
    }
    if (a->button) g_signal_handlers_disconnect_by_data (a->button, a);
    if (a->ws_dots) g_signal_handlers_disconnect_by_data (a->ws_dots, a);
    if (a->popup) g_signal_handlers_disconnect_by_data (a->popup, a);
    if (a->panel) g_signal_handlers_disconnect_by_data (a->panel, a);
    g_signal_handlers_disconnect_by_data (plugin, a);

    /* pending timeouts / idles owned by this App */
    if (a->br_timer) { g_source_remove (a->br_timer); a->br_timer = 0; }
    if (a->br_apply_id) { g_source_remove (a->br_apply_id); a->br_apply_id = 0; }
    if (a->list_refresh_id) { g_source_remove (a->list_refresh_id); a->list_refresh_id = 0; }
    if (a->clear_status_id) { g_source_remove (a->clear_status_id); a->clear_status_id = 0; }
    if (a->grab_timer) { g_source_remove (a->grab_timer); a->grab_timer = 0; }
    if (place_id) { g_source_remove (place_id); place_id = 0; }
    if (a->pa_timer) { g_source_remove (a->pa_timer); a->pa_timer = 0; }
    if (a->pa_unref_id) { g_source_remove (a->pa_unref_id); a->pa_unref_id = 0; }

    /* release the seat grab / autohide lock before tearing the popup down */
    popup_close (a);

    if (a->popup) {
        GtkWidget *popup = a->popup;
        a->popup = NULL;
        gtk_widget_destroy (popup);
        a->panel = NULL;
    }

    /* PulseAudio: free any stale context before the mainloop goes away */
    if (a->pa_stale) { pa_context_unref (a->pa_stale); a->pa_stale = NULL; }
    if (a->pa) {
        pa_context_set_state_callback (a->pa, NULL, NULL);
        pa_context_disconnect (a->pa);
        pa_context_unref (a->pa);
        a->pa = NULL;
    }
    if (a->pml) { pa_glib_mainloop_free (a->pml); a->pml = NULL; }

    new_ac_clear (a);
    g_clear_object (&a->nm);
    g_clear_object (&a->wifi);
    g_clear_object (&a->ap);
    g_clear_object (&a->pending_ap);
    g_clear_object (&a->bat);
    g_clear_object (&a->up);
    g_clear_pointer (&a->bt_busy, g_free);
    g_clear_object (&a->bt);

    if (a->css) {
        gtk_style_context_remove_provider_for_screen (gdk_screen_get_default (),
                                                      GTK_STYLE_PROVIDER (a->css));
        g_clear_object (&a->css);
    }

    g_free (a->sink); a->sink = NULL;
    g_free (a->bl_name); a->bl_name = NULL;
    g_free (a->bl_path); a->bl_path = NULL;

    /* these are static and shared across plugin instances */
    g_clear_pointer (&last_state, g_free);

    app_unref (a);
}

static void
sysmenu_construct (XfcePanelPlugin *plugin)
{
    App *a = g_new0 (App, 1);
    a->plugin = plugin;
    a->confirm = -1;
    a->refs = 1;                          /* the plugin owns the base reference */
    a->cancel = g_cancellable_new ();

    xfconf_init (NULL);
    a->css = gtk_css_provider_new ();
    gtk_style_context_add_provider_for_screen (gdk_screen_get_default (), GTK_STYLE_PROVIDER (a->css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    apply_theme (a);
    g_signal_connect (gtk_settings_get_default (), "notify::gtk-theme-name", G_CALLBACK (on_theme), a);
    g_signal_connect (gtk_settings_get_default (), "notify::gtk-application-prefer-dark-theme", G_CALLBACK (on_theme), a);

    a->button = xfce_panel_create_toggle_button ();
    GtkWidget *box = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 9);
    gtk_widget_set_margin_start (box, 6);
    gtk_widget_set_margin_end (box, 6);
    a->img_dnd = icon ("notifications-disabled-symbolic", 16);
    a->img_net = icon ("network-wireless-signal-excellent-symbolic", 16);
    a->img_vol = icon ("audio-volume-high-symbolic", 16);
    a->saver = power_saver_read ();
    a->img_mode = icon (mode_icon (a), 16);
    a->img_bat = icon ("battery-full-symbolic", 16);
    a->lbl_bat = gtk_label_new ("");
    a->ws_dots = gtk_drawing_area_new ();
    gtk_widget_set_valign (a->ws_dots, GTK_ALIGN_CENTER);
    g_signal_connect (a->ws_dots, "draw", G_CALLBACK (ws_dots_draw), a);
    gtk_box_pack_start (GTK_BOX (box), a->ws_dots, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (box), a->img_dnd, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (box), a->img_net, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (box), a->img_vol, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (box), a->img_mode, FALSE, FALSE, 0);
    GtkWidget *bbox = gtk_box_new (GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_box_pack_start (GTK_BOX (bbox), a->img_bat, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (bbox), a->lbl_bat, FALSE, FALSE, 0);
    gtk_box_pack_start (GTK_BOX (box), bbox, FALSE, FALSE, 0);
    gtk_container_add (GTK_CONTAINER (a->button), box);
    gtk_container_add (GTK_CONTAINER (plugin), a->button);
    xfce_panel_plugin_add_action_widget (plugin, a->button);
    g_signal_connect (a->button, "toggled", G_CALLBACK (on_button_toggled), a);
    gtk_widget_show_all (a->button);
    gtk_widget_hide (a->img_dnd);

    /* data sources */
    a->screen = wnck_screen_get_default ();
    wnck_screen_force_update (a->screen);
    g_signal_connect (a->screen, "viewports-changed", G_CALLBACK (on_ws_changed), a);
    g_signal_connect (a->screen, "active-workspace-changed", G_CALLBACK (on_ws_changed), a);
    ws_refresh (a);
    backlight_init (a);
    app_ref (a);
    nm_client_new_async (a->cancel, nm_ready, a);
    a->up = up_client_new ();
    if (a->up) {
        a->bat = up_client_get_display_device (a->up);
        if (a->bat) g_signal_connect (a->bat, "notify", G_CALLBACK (on_bat_notify), a);
    }
    pa_connect (a);
    bt_load (a);
    a->notifyd = xfconf_channel_get ("xfce4-notifyd");
    g_signal_connect (a->notifyd, "property-changed::/do-not-disturb", G_CALLBACK (on_dnd_changed), a);

    GFile *mf = g_file_new_for_path (POWER_MODE_CONF);
    a->mode_mon = g_file_monitor_file (mf, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
    g_object_unref (mf);
    if (a->mode_mon) g_signal_connect (a->mode_mon, "changed", G_CALLBACK (on_mode_file), a);
    autosleep_apply (a);

    g_signal_connect (plugin, "size-changed", G_CALLBACK (on_size_changed), a);
    g_signal_connect (plugin, "free-data", G_CALLBACK (plugin_free), a);
    update_indicators (a);
}

XFCE_PANEL_PLUGIN_REGISTER (sysmenu_construct);
