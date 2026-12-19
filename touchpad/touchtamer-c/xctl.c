/* X11 side: window moving/sizing, XI2 scroll guard, modifier state. */
#include "xctl.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XTest.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------- generic property helpers ---------- */

static struct {
    Display *dpy;
    Atom frame_extents;
    Atom workarea;
    Atom client_list;
    Atom wm_type;
    Atom wm_state;
    Atom active;
    bool init;
} A;

static void atoms_init(Display *dpy)
{
    if (A.init && A.dpy == dpy)
        return;
    A.dpy = dpy;
    A.frame_extents = XInternAtom(dpy, "_NET_FRAME_EXTENTS", False);
    A.workarea = XInternAtom(dpy, "_NET_WORKAREA", False);
    A.client_list = XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False);
    A.wm_type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    A.wm_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    A.active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    A.init = true;
}

static long *get_prop(Display *dpy, Window w, Atom name, unsigned long *n_out)
{
    Atom actual_type = None;
    int actual_format = 0;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    unsigned char *data = NULL;

    *n_out = 0;
    int rc = XGetWindowProperty(dpy, w, name, 0, 4096, False, AnyPropertyType,
                                &actual_type, &actual_format, &nitems,
                                &bytes_after, &data);
    if (rc != Success || !data)
        return NULL;
    if (actual_format != 32 || nitems == 0) {
        XFree(data);
        return NULL;
    }
    long *out = malloc(sizeof(long) * nitems);
    if (!out) {
        XFree(data);
        return NULL;
    }
    memcpy(out, data, sizeof(long) * nitems);
    XFree(data);
    *n_out = nitems;
    return out;
}

static bool prop_has(const long *vals, unsigned long n, Atom a)
{
    if (!vals)
        return false;
    for (unsigned long i = 0; i < n; i++) {
        if ((Atom)vals[i] == a)
            return true;
    }
    return false;
}

static void frame_extents(Display *dpy, Window w, int ext[4])
{
    ext[0] = ext[1] = ext[2] = ext[3] = 0;
    unsigned long n = 0;
    long *v = get_prop(dpy, w, A.frame_extents, &n);
    if (v) {
        if (n >= 4) {
            for (int i = 0; i < 4; i++)
                ext[i] = (int)v[i];
        }
        free(v);
    }
}

static void work_area(Display *dpy, Window root, int sw, int sh, int wa[4])
{
    unsigned long n = 0;
    long *v = get_prop(dpy, root, A.workarea, &n);
    if (v && n >= 4) {
        for (int i = 0; i < 4; i++)
            wa[i] = (int)v[i];
        free(v);
        return;
    }
    free(v);
    if (sw <= 0 || sh <= 0) {
        XWindowAttributes a;
        if (XGetWindowAttributes(dpy, root, &a)) {
            sw = a.width;
            sh = a.height;
        }
    }
    wa[0] = 0;
    wa[1] = 0;
    wa[2] = sw;
    wa[3] = sh;
}

static void abs_position(Display *dpy, Window root, Window w, int *x, int *y)
{
    Window child = None;
    int rx = 0, ry = 0;
    *x = 0;
    *y = 0;
    if (!XTranslateCoordinates(dpy, w, root, 0, 0, &rx, &ry, &child))
        return;
    *x = rx;
    *y = ry;
}

static void root_pointer(Display *dpy, Window root, int *x, int *y)
{
    Window rr = None, child = None;
    int wx = 0, wy = 0;
    unsigned int mask = 0;
    *x = 0;
    *y = 0;
    XQueryPointer(dpy, root, &rr, &child, x, y, &wx, &wy, &mask);
}

static Window active_window(Display *dpy, Window root)
{
    unsigned long n = 0;
    long *v = get_prop(dpy, root, A.active, &n);
    Window w = None;
    if (v && n >= 1)
        w = (Window)v[0];
    free(v);
    return w;
}

static bool window_viewable(Display *dpy, Window w)
{
    XWindowAttributes a;
    if (w == None)
        return false;
    if (!XGetWindowAttributes(dpy, w, &a))
        return false;
    return a.map_state == IsViewable;
}

static bool type_is_dock_or_desktop(Display *dpy, Window w, Atom dock,
                                    Atom desktop)
{
    unsigned long n = 0;
    long *v = get_prop(dpy, w, A.wm_type, &n);
    bool bad = prop_has(v, n, dock) || prop_has(v, n, desktop);
    free(v);
    return bad;
}

static bool is_maximized(Display *dpy, Window w, Atom maxh, Atom maxv)
{
    unsigned long n = 0;
    long *v = get_prop(dpy, w, A.wm_state, &n);
    bool m = prop_has(v, n, maxh) || prop_has(v, n, maxv);
    free(v);
    return m;
}

static void send_cm(Display *dpy, Window root, Window w, Atom type, long d0,
                    long d1, long d2, long d3, long d4)
{
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = type;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = d0;
    ev.xclient.data.l[1] = d1;
    ev.xclient.data.l[2] = d2;
    ev.xclient.data.l[3] = d3;
    ev.xclient.data.l[4] = d4;
    XSendEvent(dpy, root, False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(dpy);
}

static void frame_rect(Display *dpy, Window root, Window w, int out[4])
{
    XWindowAttributes a;
    int ext[4];
    int ax = 0, ay = 0;
    memset(&a, 0, sizeof(a));
    XGetWindowAttributes(dpy, w, &a);
    frame_extents(dpy, w, ext);
    abs_position(dpy, root, w, &ax, &ay);
    out[0] = ax - ext[0];
    out[1] = ay - ext[2];
    out[2] = a.width + ext[0] + ext[1];
    out[3] = a.height + ext[2] + ext[3];
}

static void maximize_msg(Display *dpy, Window root, Atom atom_state, Atom maxh,
                         Atom maxv, Window w, bool enabled)
{
    long action = enabled ? 1 : 0;
    send_cm(dpy, root, w, atom_state, action, (long)maxv, (long)maxh, 2, 0);
}

/* ---------- Compiz D-Bus move grab ---------- */

static bool compiz_move(WindowMover *m, const char *method, Window win, int x,
                        int y, bool with_win)
{
    if (!m->bus) {
        GError *err = NULL;
        m->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
        if (!m->bus) {
            if (err)
                g_error_free(err);
            return false;
        }
    }

    int n_items = with_win ? 4 : 1;
    char sig[64];
    int p = 0;
    sig[p++] = '(';
    for (int i = 0; i < n_items; i++) {
        sig[p++] = 's';
        sig[p++] = 'i';
    }
    sig[p++] = ')';
    sig[p] = '\0';

    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE(sig));
    /* Compiz takes a flat list of (name, value) pairs: s i s i ... Each item
     * must be added on its own; adding "si" as one value made an invalid
     * message, so Compiz started a move with no window and nothing moved. */
    g_variant_builder_add(&b, "s", "root");
    g_variant_builder_add(&b, "i", (gint32)m->root);
    if (with_win) {
        g_variant_builder_add(&b, "s", "window");
        g_variant_builder_add(&b, "i", (gint32)win);
        g_variant_builder_add(&b, "s", "x");
        g_variant_builder_add(&b, "i", (gint32)x);
        g_variant_builder_add(&b, "s", "y");
        g_variant_builder_add(&b, "i", (gint32)y);
    }
    GVariant *params = g_variant_builder_end(&b);

    GError *err = NULL;
    GVariant *reply = g_dbus_connection_call_sync(
        m->bus, "org.freedesktop.compiz",
        "/org/freedesktop/compiz/move/allscreens/initiate_button",
        "org.freedesktop.compiz", method, params, NULL, G_DBUS_CALL_FLAGS_NONE,
        300, NULL, &err);
    if (reply) {
        g_variant_unref(reply);
        return true;
    }
    if (err)
        g_error_free(err);
    return false;
}

static bool compiz_grab(WindowMover *m, int px, int py)
{
    XTestFakeMotionEvent(m->dpy, DefaultScreen(m->dpy), px, py, 0);
    XFlush(m->dpy);
    bool ok = compiz_move(m, "activate", m->wid, px, py, true);
    if (ok) {
        m->grab_px = px;
        m->grab_py = py;
        m->grab_wx = m->want_x;
        m->grab_wy = m->want_y;
    }
    return ok;
}

static void compiz_release(WindowMover *m)
{
    XSync(m->dpy, False);
    tt_sleep_ms(12);
    compiz_move(m, "deactivate", None, 0, 0, false);
}

/* ---------- WindowMover ---------- */

void mover_init(WindowMover *m, Display *dpy)
{
    atoms_init(dpy);
    memset(m, 0, sizeof(*m));
    m->dpy = dpy;
    m->root = DefaultRootWindow(dpy);
    XWindowAttributes a;
    if (XGetWindowAttributes(dpy, m->root, &a)) {
        m->screen_w = a.width;
        m->screen_h = a.height;
    }
    m->atom_moveresize = XInternAtom(dpy, "_NET_MOVERESIZE_WINDOW", False);
    m->atom_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    m->atom_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    m->atom_max_h = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    m->atom_max_v = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    m->atom_dock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    m->atom_desktop = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    m->atom_fullscreen = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    m->wm_grab = false;
}

static void activate_window(Display *dpy, Window root, Window w, Atom atom)
{
    XEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.xclient.type = ClientMessage;
    ev.xclient.window = w;
    ev.xclient.message_type = atom;
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = 2;
    ev.xclient.data.l[1] = CurrentTime;
    ev.xclient.data.l[2] = 0;
    ev.xclient.data.l[3] = 0;
    ev.xclient.data.l[4] = 0;
    XSendEvent(dpy, root, False,
               SubstructureRedirectMask | SubstructureNotifyMask, &ev);
    XFlush(dpy);
}

static Window window_under_pointer(WindowMover *m, int *out_px, int *out_py)
{
    int px = 0, py = 0;
    root_pointer(m->dpy, m->root, &px, &py);
    *out_px = px;
    *out_py = py;

    unsigned long n = 0;
    long *ids = get_prop(m->dpy, m->root, A.client_list, &n);
    Window found = None;
    for (unsigned long k = n; k > 0; k--) {
        Window wid = (Window)ids[k - 1];
        if (!window_viewable(m->dpy, wid))
            continue;
        if (type_is_dock_or_desktop(m->dpy, wid, m->atom_dock,
                                    m->atom_desktop))
            continue;
        XWindowAttributes a;
        int ext[4];
        int ax = 0, ay = 0;
        if (!XGetWindowAttributes(m->dpy, wid, &a))
            continue;
        frame_extents(m->dpy, wid, ext);
        abs_position(m->dpy, m->root, wid, &ax, &ay);
        int fx = ax - ext[0];
        int fy = ay - ext[2];
        int fw = a.width + ext[0] + ext[1];
        int fh = a.height + ext[2] + ext[3];
        if (fx <= px && px < fx + fw && fy <= py && py < fy + fh) {
            found = wid;
            break;
        }
    }
    free(ids);
    return found;
}

/* Current frame rectangle of a managed client (frame = client + decorations). */
static void mover_frame_now(WindowMover *m, Window w, int *x, int *y, int *fw, int *fh)
{
    XWindowAttributes a;
    int ext[4];
    int ax = 0, ay = 0;
    if (!XGetWindowAttributes(m->dpy, w, &a)) {
        a.width = 0;
        a.height = 0;
    }
    frame_extents(m->dpy, w, ext);
    abs_position(m->dpy, m->root, w, &ax, &ay);
    *x = ax - ext[0];
    *y = ay - ext[2];
    *fw = a.width + ext[0] + ext[1];
    *fh = a.height + ext[2] + ext[3];
}

/* Wait (bounded) until the window manager has applied what we asked for:
 * not maximized any more and smaller than the old maximized size want_w x
 * want_h (when want_w > 0),
 * and active (when want_active). Starting the Compiz move before that made
 * it move the window from its old place, so the window jumped. Apps that
 * answer resizes slowly (Firefox, GTK) or windows that were not focused
 * need more than a fixed short sleep. Runs only once, at gesture start. */
static void wait_settled(WindowMover *m, Window w, int want_w, int want_h,
                         bool want_active, int timeout_ms)
{
    double end = tt_now() + timeout_ms / 1000.0;
    for (;;) {
        XSync(m->dpy, False);
        bool ok = true;
        if (want_w > 0) {
            unsigned long n = 0;
            long *st = get_prop(m->dpy, w, m->atom_state, &n);
            if (prop_has(st, n, m->atom_max_h) || prop_has(st, n, m->atom_max_v))
                ok = false;
            free(st);
            int x, y, fw, fh;
            mover_frame_now(m, w, &x, &y, &fw, &fh);
            /* want_w/h = the maximized size we are leaving: settled once
             * the frame is clearly smaller (Compiz may round the new size). */
            if (fw > want_w - 40 && fh > want_h - 40)
                ok = false;
        }
        if (want_active && active_window(m->dpy, m->root) != w)
            ok = false;
        if (ok || tt_now() >= end)
            return;
        tt_sleep_ms(5);
    }
}

static void mover_move_resize(WindowMover *m, Window w, int x, int y, int ww,
                              int hh, bool with_size)
{
    if (with_size) {
        int ext[4];
        frame_extents(m->dpy, w, ext);
        ww = ww - ext[0] - ext[1];
        hh = hh - ext[2] - ext[3];
        if (ww < 1)
            ww = 1;
        if (hh < 1)
            hh = 1;
    }
    int present = with_size ? 0x03 | 0x0C : 0x03;
    int flags = 1 | (present << 8) | (2 << 12);
    send_cm(m->dpy, m->root, w, m->atom_moveresize, flags, x, y, ww, hh);
}

bool mover_begin(WindowMover *m, double px_per_count)
{
    int cx = 0, cy = 0;
    Window wid = window_under_pointer(m, &cx, &cy);
    if (wid == None || wid == m->root)
        return false;
    if (!window_viewable(m->dpy, wid))
        return false;
    if (type_is_dock_or_desktop(m->dpy, wid, m->atom_dock, m->atom_desktop))
        return false;

    unsigned long n = 0;
    long *state = get_prop(m->dpy, wid, m->atom_state, &n);
    if (prop_has(state, n, m->atom_fullscreen)) {
        free(state);
        return false;
    }
    bool maximized = prop_has(state, n, m->atom_max_h) ||
                     prop_has(state, n, m->atom_max_v);
    free(state);

    XWindowAttributes a;
    if (!XGetWindowAttributes(m->dpy, wid, &a))
        return false;
    int ext[4];
    frame_extents(m->dpy, wid, ext);
    int abs_x = 0, abs_y = 0;
    abs_position(m->dpy, m->root, wid, &abs_x, &abs_y);
    int frame_w = a.width + ext[0] + ext[1];
    int frame_h = a.height + ext[2] + ext[3];
    int frame_x, frame_y;

    if (maximized) {
        int old_w = frame_w, old_h = frame_h;
        int wa[4];
        work_area(m->dpy, m->root, m->screen_w, m->screen_h, wa);
        int wx = wa[0], wy = wa[1], ww = wa[2], wh = wa[3];
        frame_w = (int)(ww * 0.75);
        frame_h = (int)(wh * 0.75);
        frame_x = cx - (int)((double)(cx - wx) * frame_w / (ww > 0 ? ww : 1));
        frame_y = cy - (int)((double)(cy - wy) * frame_h / (wh > 0 ? wh : 1));
        maximize_msg(m->dpy, m->root, m->atom_state, m->atom_max_h,
                     m->atom_max_v, wid, false);
        tt_sleep_ms(20);
        mover_move_resize(m, wid, frame_x, frame_y, frame_w, frame_h, true);
        wait_settled(m, wid, old_w, old_h, false, 250);
    } else {
        frame_x = abs_x - ext[0];
        frame_y = abs_y - ext[2];
    }

    m->win = wid;
    m->wid = wid;
    m->want_x = (double)frame_x;
    m->want_y = (double)frame_y;
    m->want_cx = (double)cx;
    m->want_cy = (double)cy;
    m->frame_w = (double)frame_w;
    m->frame_h = (double)frame_h;
    m->px_per_count = px_per_count > 0.1 ? px_per_count : 0.1;

    if (active_window(m->dpy, m->root) != wid) {
        activate_window(m->dpy, m->root, wid, m->atom_active);
        wait_settled(m, wid, 0, 0, true, 150);
    }
    XRaiseWindow(m->dpy, wid);
    XFlush(m->dpy);

    /* Start from where the window really is now, not where we asked it to
     * be: if the window manager was still busy, the move stays exact. */
    {
        int rx, ry, rw, rh;
        mover_frame_now(m, wid, &rx, &ry, &rw, &rh);
        if (rw > 0 && rh > 0) {
            m->want_x = (double)rx;
            m->want_y = (double)ry;
            m->frame_w = (double)rw;
            m->frame_h = (double)rh;
        }
    }

    m->wm_grab = compiz_grab(m, cx, cy);
    return true;
}

void mover_move(WindowMover *m, double dx, double dy)
{
    if (m->win == None)
        return;

    int wa[4];
    work_area(m->dpy, m->root, m->screen_w, m->screen_h, wa);
    int wx = wa[0], wy = wa[1], ww = wa[2], wh = wa[3];
    const double keep_x = 120.0;
    const double keep_y = 40.0;
    double min_x = wx + keep_x - m->frame_w;
    double max_x = wx + ww - keep_x;
    double min_y = wy + keep_y - m->frame_h;
    double max_y = wy + wh - keep_y;

    double fx = tt_clampd(m->want_x + dx, min_x, max_x);
    double fy = tt_clampd(m->want_y + dy, min_y, max_y);
    dx = fx - m->want_x;
    dy = fy - m->want_y;

    if (m->wm_grab) {
        const double margin = 30.0;
        double tx = m->grab_px + (fx - m->grab_wx);
        double ty = m->grab_py + (fy - m->grab_wy);
        if (!(margin <= tx && tx < m->screen_w - margin && margin <= ty &&
              ty < m->screen_h - margin)) {
            compiz_release(m);
            if (!compiz_grab(m, m->screen_w / 2, m->screen_h / 2)) {
                m->wm_grab = false;
                int px = 0, py = 0;
                root_pointer(m->dpy, m->root, &px, &py);
                m->want_cx = (double)px;
                m->want_cy = (double)py;
            }
            tx = m->grab_px + (fx - m->grab_wx);
            ty = m->grab_py + (fy - m->grab_wy);
        }
        m->want_x = fx;
        m->want_y = fy;
        if (m->wm_grab) {
            XTestFakeMotionEvent(m->dpy, DefaultScreen(m->dpy), (int)lround(tx),
                                 (int)lround(ty), 0);
            XFlush(m->dpy);
            return;
        }
    }

    m->want_x = fx;
    m->want_y = fy;
    m->want_cx += dx;
    m->want_cy += dy;
    mover_move_resize(m, m->win, (int)lround(fx), (int)lround(fy), 0, 0, false);

    int cx = (int)lround(m->want_cx);
    int cy = (int)lround(m->want_cy);
    if (cx < 0)
        cx = 0;
    if (cx > m->screen_w - 1)
        cx = m->screen_w - 1;
    if (cy < 0)
        cy = 0;
    if (cy > m->screen_h - 1)
        cy = m->screen_h - 1;
    XWarpPointer(m->dpy, None, m->root, 0, 0, 0, 0, cx, cy);
    XFlush(m->dpy);
}

void mover_end(WindowMover *m)
{
    if (m->wm_grab) {
        m->wm_grab = false;
        compiz_release(m);
    }
    m->win = None;
    m->wid = None;
}

/* ---------- WindowSizer ---------- */

static const double LEVELS[5] = {0.0, 0.95, 0.90, 0.75, 0.40};
static const int LAST_LEVEL = 4;
static const int MIN_WIDTH = 300;

void sizer_init(WindowSizer *s, Display *dpy)
{
    atoms_init(dpy);
    memset(s, 0, sizeof(*s));
    s->dpy = dpy;
    s->root = DefaultRootWindow(dpy);
    s->atom_moveresize = XInternAtom(dpy, "_NET_MOVERESIZE_WINDOW", False);
    s->atom_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    s->atom_active = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
    s->atom_max_h = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_HORZ", False);
    s->atom_max_v = XInternAtom(dpy, "_NET_WM_STATE_MAXIMIZED_VERT", False);
    s->atom_dock = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    s->atom_desktop = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DESKTOP", False);
    s->atom_fullscreen = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
}

static void sizer_move_resize(WindowSizer *s, Window w, int x, int y, int ww,
                              int hh)
{
    int ext[4];
    frame_extents(s->dpy, w, ext);
    /* StaticGravity anchors the client window; Compiz honours it exactly. */
    int cx = x + ext[0];
    int cy = y + ext[2];
    ww = ww - ext[0] - ext[1];
    hh = hh - ext[2] - ext[3];
    if (ww < 1)
        ww = 1;
    if (hh < 1)
        hh = 1;
    int flags = 10 | (0x0F << 8) | (2 << 12);
    send_cm(s->dpy, s->root, w, s->atom_moveresize, flags, cx, cy, ww, hh);
}

static bool sizer_resizable(Display *dpy, Window w)
{
    XSizeHints hints;
    long supplied = 0;
    memset(&hints, 0, sizeof(hints));
    if (!XGetWMNormalHints(dpy, w, &hints, &supplied))
        return true;
    bool has_min = (hints.flags & PMinSize) != 0;
    bool has_max = (hints.flags & PMaxSize) != 0;
    if (has_min && has_max && hints.max_width > 0 && hints.max_height > 0 &&
        hints.min_width == hints.max_width &&
        hints.min_height == hints.max_height)
        return false;
    return true;
}

static bool sizer_valid(WindowSizer *s, Window w)
{
    if (!window_viewable(s->dpy, w))
        return false;
    if (type_is_dock_or_desktop(s->dpy, w, s->atom_dock, s->atom_desktop))
        return false;

    unsigned long n = 0;
    long *v = get_prop(s->dpy, w, A.wm_state, &n);
    bool fullscreen = prop_has(v, n, s->atom_fullscreen);
    free(v);
    if (fullscreen)
        return false;
    return sizer_resizable(s->dpy, w);
}

/* WM_NORMAL_HINTS as increments and client-size limits (0 means absent). */
static void sizer_hints(Display *dpy, Window w, int *w_inc, int *h_inc,
                        int *min_w, int *min_h, int *max_w, int *max_h)
{
    XSizeHints hints;
    long supplied = 0;
    memset(&hints, 0, sizeof(hints));
    *w_inc = *h_inc = *min_w = *min_h = *max_w = *max_h = 0;
    if (!XGetWMNormalHints(dpy, w, &hints, &supplied))
        return;
    if ((hints.flags & PResizeInc) && hints.width_inc > 0)
        *w_inc = hints.width_inc;
    if ((hints.flags & PResizeInc) && hints.height_inc > 0)
        *h_inc = hints.height_inc;
    if ((hints.flags & PMinSize) && hints.min_width > 0)
        *min_w = hints.min_width;
    if ((hints.flags & PMinSize) && hints.min_height > 0)
        *min_h = hints.min_height;
    if ((hints.flags & PMaxSize) && hints.max_width > 0)
        *max_w = hints.max_width;
    if ((hints.flags & PMaxSize) && hints.max_height > 0)
        *max_h = hints.max_height;
}

/* Slack per axis for the geometry a WM can actually produce. */
static void sizer_tolerances(Display *dpy, Window w, int ww, int wh,
                             double *tol_x, double *tol_y)
{
    int w_inc, h_inc, min_w, min_h, max_w, max_h;
    sizer_hints(dpy, w, &w_inc, &h_inc, &min_w, &min_h, &max_w, &max_h);
    *tol_x = 0.02 * ww;
    if (w_inc + 2 > *tol_x)
        *tol_x = w_inc + 2;
    *tol_y = 0.02 * wh;
    if (h_inc + 2 > *tol_y)
        *tol_y = h_inc + 2;
}

/* Frame size for a level, clamped to the window's min/max hints. */
static void sizer_level_frame(Display *dpy, Window w, int ww, int wh,
                              double level, double *fw, double *fh)
{
    int ext[4];
    frame_extents(dpy, w, ext);
    int w_inc, h_inc, min_w, min_h, max_w, max_h;
    sizer_hints(dpy, w, &w_inc, &h_inc, &min_w, &min_h, &max_w, &max_h);
    (void)w_inc;
    (void)h_inc;
    double x = ww * level;
    double y = wh * level;
    if (max_w && x > max_w + ext[0] + ext[1])
        x = max_w + ext[0] + ext[1];
    if (max_h && y > max_h + ext[2] + ext[3])
        y = max_h + ext[2] + ext[3];
    if (min_w && x < min_w + ext[0] + ext[1])
        x = min_w + ext[0] + ext[1];
    if (min_h && y < min_h + ext[2] + ext[3])
        y = min_h + ext[2] + ext[3];
    *fw = x;
    *fh = y;
}

/* Returns 0 for maximised, -1 for "do nothing", else a level index. */
static int sizer_target_level(Display *dpy, Window root, Window w, int ww,
                              int wh, int step)
{
    int r[4];
    frame_rect(dpy, root, w, r);
    double fw = r[2], fh = r[3];
    double tol_x, tol_y;
    sizer_tolerances(dpy, w, ww, wh, &tol_x, &tol_y);

    int pick = -1;
    for (int i = 1; i <= LAST_LEVEL; i++) {
        double tw, th;
        sizer_level_frame(dpy, w, ww, wh, LEVELS[i], &tw, &th);
        if (step < 0) {
            /* Bigger: first level larger by more than the slack. */
            if (tw > fw + tol_x || th > fh + tol_y) {
                if (pick < 0 || LEVELS[i] < LEVELS[pick])
                    pick = i;
            }
        } else {
            /* Smaller: last level smaller by more than the slack. */
            if (tw < fw - tol_x || th < fh - tol_y) {
                if (pick < 0 || LEVELS[i] > LEVELS[pick])
                    pick = i;
            }
        }
    }
    if (step < 0)
        return pick < 0 ? 0 : pick;
    return pick;
}

void sizer_step_size(WindowSizer *s, int step)
{
    if (tt_now() < s->busy_until)
        return;
    Window w = active_window(s->dpy, s->root);
    if (!sizer_valid(s, w))
        return;

    int wa[4];
    work_area(s->dpy, s->root, 0, 0, wa);
    int wx = wa[0], wy = wa[1], ww = wa[2], wh = wa[3];
    bool maximized = is_maximized(s->dpy, w, s->atom_max_h, s->atom_max_v);

    int target;
    if (maximized) {
        if (step < 0)
            return;
        target = 1;
    } else {
        target = sizer_target_level(s->dpy, s->root, w, ww, wh, step);
        if (target < 0)
            return;
    }

    if (target == 0) {
        maximize_msg(s->dpy, s->root, s->atom_state, s->atom_max_h,
                     s->atom_max_v, w, true);
        s->busy_until = tt_now() + 0.20;
        return;
    }

    double tfw, tfh;
    sizer_level_frame(s->dpy, w, ww, wh, LEVELS[target], &tfw, &tfh);
    int nw = (int)(tfw + 0.5);
    int nh = (int)(tfh + 0.5);
    int nx = wx + (ww - nw) / 2;
    int ny = wy + (wh - nh) / 2;

    if (maximized) {
        /* Unmaximise and apply the geometry back-to-back, without sleeping. */
        maximize_msg(s->dpy, s->root, s->atom_state, s->atom_max_h,
                     s->atom_max_v, w, false);
    }
    sizer_move_resize(s, w, nx, ny, nw, nh);
    s->busy_until = tt_now() + 0.20;
}

void sizer_adjust_width(WindowSizer *s, int delta)
{
    if (tt_now() < s->busy_until)
        return;
    Window w = active_window(s->dpy, s->root);
    if (!sizer_valid(s, w))
        return;

    int wa[4];
    work_area(s->dpy, s->root, 0, 0, wa);
    int wx = wa[0], wy = wa[1], ww = wa[2], wh = wa[3];

    if (is_maximized(s->dpy, w, s->atom_max_h, s->atom_max_v)) {
        if (delta > 0)
            return;
        maximize_msg(s->dpy, s->root, s->atom_state, s->atom_max_h,
                     s->atom_max_v, w, false);
        int new_w = ww + delta;
        if (new_w < MIN_WIDTH)
            new_w = MIN_WIDTH;
        sizer_move_resize(s, w, wx, wy, new_w, wh);
        s->busy_until = tt_now() + 0.20;
        return;
    }

    int r[4];
    frame_rect(s->dpy, s->root, w, r);
    int fx = r[0], fy = r[1], fw = r[2], fh = r[3];
    int new_w = fw + delta;
    if (delta > 0) {
        int room = wx + ww - fx;
        if (new_w > room)
            new_w = (room > fw) ? room : fw;
    } else if (new_w < MIN_WIDTH) {
        new_w = (fw < MIN_WIDTH) ? fw : MIN_WIDTH;
    }
    sizer_move_resize(s, w, fx, fy, new_w, fh);
    s->busy_until = tt_now() + 0.20;
}

/* ---------- ScrollGuard ---------- */

static void cache_dir(char *buf, size_t n)
{
    const char *h = getenv("HOME");
    snprintf(buf, n, "%s/.cache/touchtamer", (h && h[0]) ? h : ".");
}

static void scroll_state_path(char *buf, size_t n)
{
    const char *h = getenv("HOME");
    snprintf(buf, n, "%s/.cache/touchtamer/scroll-original",
             (h && h[0]) ? h : ".");
}

static int find_xi_device(Display *dpy, const char *name)
{
    int ndev = 0;
    XIDeviceInfo *info = XIQueryDevice(dpy, XIAllDevices, &ndev);
    if (!info)
        return -1;
    int found = -1;
    for (int i = 0; i < ndev; i++) {
        if (info[i].name && strcmp(info[i].name, name) == 0) {
            found = info[i].deviceid;
            break;
        }
    }
    XIFreeDeviceInfo(info);
    return found;
}

static bool xi_fetch(ScrollGuard *g, long out[3], Atom *type, int *fmt)
{
    unsigned char *data = NULL;
    Atom atype = None;
    int afmt = 0;
    unsigned long nitems = 0, after = 0;
    int rc = XIGetProperty(g->dpy, g->devid, g->prop, 0, 3, False,
                           AnyPropertyType, &atype, &afmt, &nitems, &after,
                           &data);
    if (rc == Success && data && afmt == 32 && nitems >= 3) {
        long *lp = (long *)data;
        out[0] = lp[0];
        out[1] = lp[1];
        out[2] = lp[2];
        *type = atype;
        *fmt = afmt;
        XFree(data);
        return true;
    }
    if (data)
        XFree(data);
    return false;
}

static void xi_set(ScrollGuard *g, const long vals[3])
{
    if (!g->can_set)
        return;
    long data[3] = {vals[0], vals[1], vals[2]};
    XIChangeProperty(g->dpy, g->devid, g->prop, g->ptype, g->pformat,
                     PropModeReplace, (unsigned char *)data, 3);
    XSync(g->dpy, False);
}

static void guard_cleanup_crash(ScrollGuard *g)
{
    char path[1024];
    scroll_state_path(path, sizeof(path));
    FILE *fh = fopen(path, "r");
    if (!fh)
        return;

    char buf[512];
    size_t got = fread(buf, 1, sizeof(buf) - 1, fh);
    buf[got] = '\0';
    fclose(fh);

    long vals[8];
    int n = 0;
    bool valid = true;
    char *p = buf;
    while (*p) {
        while (*p && isspace((unsigned char)*p))
            p++;
        if (!*p)
            break;
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) {
            valid = false;
            break;
        }
        if (n < 8)
            vals[n] = v;
        n++;
        p = end;
    }
    if (!valid)
        return;
    if (n == 3)
        xi_set(g, vals);
    unlink(path);
}

void guard_init(ScrollGuard *g, Display *dpy, const char *device_name,
                int enabled)
{
    memset(g, 0, sizeof(*g));
    g->dpy = dpy;
    g->enabled = enabled != 0;
    g->disabled = false;
    g->can_set = false;
    g->original[0] = 1;
    g->original[1] = 0;
    g->original[2] = 0;

    if (!device_name || !device_name[0])
        return;

    g->devid = find_xi_device(dpy, device_name);
    if (g->devid < 0)
        return;

    g->prop = XInternAtom(dpy, "libinput Scroll Method Enabled", False);
    long vals[3];
    Atom type = None;
    int fmt = 0;
    if (xi_fetch(g, vals, &type, &fmt)) {
        g->ptype = type;
        g->pformat = fmt;
        g->can_set = true;
    } else {
        g->ptype = XA_INTEGER;
        g->pformat = 32;
    }

    guard_cleanup_crash(g);

    if (xi_fetch(g, vals, &type, &fmt)) {
        g->original[0] = vals[0];
        g->original[1] = vals[1];
        g->original[2] = vals[2];
        g->ptype = type;
        g->pformat = fmt;
        g->can_set = true;
    }
    if (g->original[0] == 0 && g->original[1] == 0 && g->original[2] == 0) {
        g->original[0] = 1;
        g->original[1] = 0;
        g->original[2] = 0;
    }
}

void guard_disable(ScrollGuard *g)
{
    if (!g->enabled || g->disabled)
        return;

    char dir[512];
    char path[1024];
    cache_dir(dir, sizeof(dir));
    mkdir(dir, 0755);
    scroll_state_path(path, sizeof(path));

    FILE *fh = fopen(path, "w");
    if (!fh)
        return;
    fprintf(fh, "%ld %ld %ld", g->original[0], g->original[1], g->original[2]);
    fclose(fh);

    long zeros[3] = {0, 0, 0};
    xi_set(g, zeros);
    g->disabled = true;
}

void guard_restore(ScrollGuard *g)
{
    if (!g->disabled)
        return;
    xi_set(g, g->original);
    g->disabled = false;
    char path[1024];
    scroll_state_path(path, sizeof(path));
    unlink(path);
}

/* ---------- ModifierState ---------- */

static bool parse_mod_token(const char *tok, size_t len, bool *ctrl, bool *alt,
                            bool *shift)
{
    if (len == 4 && strncmp(tok, "ctrl", 4) == 0) {
        *ctrl = true;
        return true;
    }
    if (len == 7 && strncmp(tok, "control", 7) == 0) {
        *ctrl = true;
        return true;
    }
    if (len == 3 && strncmp(tok, "alt", 3) == 0) {
        *alt = true;
        return true;
    }
    if (len == 5 && strncmp(tok, "shift", 5) == 0) {
        *shift = true;
        return true;
    }
    return false;
}

void modifiers_init(ModifierState *m, Display *dpy, const char *names)
{
    memset(m, 0, sizeof(*m));
    m->dpy = dpy;

    if (names) {
        const char *p = names;
        while (*p) {
            while (*p == '+' || *p == ',' || *p == ' ' || *p == '\t')
                p++;
            const char *start = p;
            while (*p && *p != '+' && *p != ',' && *p != ' ' && *p != '\t')
                p++;
            if (p > start)
                parse_mod_token(start, (size_t)(p - start), &m->want_ctrl,
                                &m->want_alt, &m->want_shift);
        }
    }
    if (!m->want_ctrl && !m->want_alt && !m->want_shift) {
        m->want_ctrl = true;
        m->want_shift = true;
    }

    m->ctrl[0] = XKeysymToKeycode(dpy, XStringToKeysym("Control_L"));
    m->ctrl[1] = XKeysymToKeycode(dpy, XStringToKeysym("Control_R"));
    m->alt[0] = XKeysymToKeycode(dpy, XStringToKeysym("Alt_L"));
    m->alt[1] = XKeysymToKeycode(dpy, XStringToKeysym("Alt_R"));
    m->shift[0] = XKeysymToKeycode(dpy, XStringToKeysym("Shift_L"));
    m->shift[1] = XKeysymToKeycode(dpy, XStringToKeysym("Shift_R"));
}

static bool any_pressed(const KeyCode codes[2], const char keys[32])
{
    for (int i = 0; i < 2; i++) {
        KeyCode c = codes[i];
        if (c && (keys[c / 8] & (1 << (c % 8))))
            return true;
    }
    return false;
}

bool modifiers_down(ModifierState *m)
{
    char keys[32];
    XQueryKeymap(m->dpy, keys);
    if (m->want_ctrl && !any_pressed(m->ctrl, keys))
        return false;
    if (m->want_alt && !any_pressed(m->alt, keys))
        return false;
    if (m->want_shift && !any_pressed(m->shift, keys))
        return false;
    return true;
}
