/* On-screen level panel, Xlib + cairo. See hud.h. */
#include "hud.h"
#include "numpanel.h"

#include <X11/XF86keysym.h>
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/Xrandr.h>
#include <cairo/cairo-xlib.h>
#include <glib-unix.h>
#include <glib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 280
#define H 56
#define RADIUS 18.0
#define BAR_X 54
#define BAR_W 160
#define ICON_W 46          /* speaker click area */
#define DOCK_CLEARANCE 74   /* same as the number panel */

struct Hud {
    const Config *cfg;
    HudKeyCallback cb;
    HudSetCallback set;
    void *user;
    Display *dpy;
    Window win;
    Colormap cmap;
    cairo_surface_t *surf;
    int xi_op;
    guint src, timeout;
    bool shown;
    int lift, x, y;
    int target, pct;
    bool muted;
    bool drag;
    Cursor hand;
};

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r)
{
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(cr);
}

static void icon_speaker(cairo_t *cr, double cx, double cy, int pct, bool muted)
{
    cairo_move_to(cr, cx - 10, cy - 3.5);
    cairo_line_to(cr, cx - 6, cy - 3.5);
    cairo_line_to(cr, cx - 0.5, cy - 8);
    cairo_line_to(cr, cx - 0.5, cy + 8);
    cairo_line_to(cr, cx - 6, cy + 3.5);
    cairo_line_to(cr, cx - 10, cy + 3.5);
    cairo_close_path(cr);
    cairo_fill_preserve(cr);
    cairo_stroke(cr);
    if (muted || pct <= 0) {
        cairo_move_to(cr, cx + 4, cy - 3.5);
        cairo_line_to(cr, cx + 11, cy + 3.5);
        cairo_move_to(cr, cx + 11, cy - 3.5);
        cairo_line_to(cr, cx + 4, cy + 3.5);
        cairo_stroke(cr);
        return;
    }
    int waves = pct < 34 ? 1 : pct < 67 ? 2 : 3;
    for (int i = 0; i < waves; i++) {
        cairo_new_sub_path(cr);
        cairo_arc(cr, cx - 0.5, cy, 4.5 + i * 3.6, -M_PI / 4, M_PI / 4);
        cairo_stroke(cr);
    }
}

static void icon_sun(cairo_t *cr, double cx, double cy)
{
    cairo_arc(cr, cx, cy, 4.3, 0, 2 * M_PI);
    cairo_fill(cr);
    for (int i = 0; i < 8; i++) {
        double a = i * M_PI / 4;
        cairo_move_to(cr, cx + cos(a) * 7.3, cy + sin(a) * 7.3);
        cairo_line_to(cr, cx + cos(a) * 10, cy + sin(a) * 10);
    }
    cairo_stroke(cr);
}

static void draw(Hud *h)
{
    cairo_t *cr = cairo_create(h->surf);
    cairo_push_group(cr);                 /* one blit: no flicker while held */
    rounded(cr, 0.5, 0.5, W - 1, H - 1, RADIUS);
    cairo_set_source_rgba(cr, 0.08, 0.08, 0.10, 0.58);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    double cy = H / 2.0;
    bool off = h->target == HUD_VOLUME && h->muted;
    cairo_set_source_rgba(cr, 1, 1, 1, off ? 0.60 : 0.95);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    if (h->target == HUD_BRIGHTNESS)
        icon_sun(cr, 30, cy);
    else
        icon_speaker(cr, 30, cy, h->pct, h->muted);

    const double bx = BAR_X, bw = BAR_W, bh = 6;
    rounded(cr, bx, cy - bh / 2, bw, bh, bh / 2);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.20);
    cairo_fill(cr);
    double f = tt_clampd(h->pct / 100.0, 0.0, 1.0) * bw;
    if (f > 0) {
        rounded(cr, bx, cy - bh / 2, f < bh ? bh : f, bh, bh / 2);
        if (off)
            cairo_set_source_rgba(cr, 1, 1, 1, 0.40);
        else
            cairo_set_source_rgba(cr, 0.31, 0.63, 1.0, 1.0);
        cairo_fill(cr);
    }
    cairo_arc(cr, bx + f, cy, h->drag ? 8 : 6.5, 0, 2 * M_PI);   /* handle: it can be dragged */
    cairo_set_source_rgba(cr, 1, 1, 1, off ? 0.70 : 1.0);
    cairo_fill(cr);

    char t[16];
    snprintf(t, sizeof(t), "%d%%", h->pct);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 13);
    cairo_text_extents_t te;
    cairo_text_extents(cr, t, &te);
    cairo_set_source_rgba(cr, 1, 1, 1, off ? 0.60 : 0.95);
    cairo_move_to(cr, W - 18 - te.x_advance, cy + 4.6);
    cairo_show_text(cr, t);

    cairo_pop_group_to_source(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(h->surf);
    XFlush(h->dpy);
}

/* Bottom centre of the primary monitor, above the dock and the number panel. */
static void place(Hud *h)
{
    int scr = DefaultScreen(h->dpy), n = 0;
    int mx = 0, my = 0, mw = DisplayWidth(h->dpy, scr), mh = DisplayHeight(h->dpy, scr);
    XRRMonitorInfo *m = XRRGetMonitors(h->dpy, RootWindow(h->dpy, scr), True, &n);
    for (int i = 0; m && i < n; i++) {
        if (m[i].primary || n == 1) {
            mx = m[i].x; my = m[i].y; mw = m[i].width; mh = m[i].height;
            break;
        }
    }
    if (m)
        XRRFreeMonitors(m);
    h->x = mx + (mw - W) / 2;
    h->y = my + mh - DOCK_CLEARANCE - H - h->lift;
    XMoveWindow(h->dpy, h->win, h->x, h->y);
}

static gboolean hide_cb(gpointer data)
{
    Hud *h = data;
    h->timeout = 0;
    h->shown = false;
    XUnmapWindow(h->dpy, h->win);
    XFlush(h->dpy);
    return G_SOURCE_REMOVE;
}

/* (Re)start the hide timer; never while the handle is held. */
static void arm_hide(Hud *h)
{
    if (h->timeout)
        g_source_remove(h->timeout);
    h->timeout = h->drag ? 0 : g_timeout_add((guint)h->cfg->hide_after_ms, hide_cb, h);
}

void hud_show(Hud *h, int target, int pct, bool muted)
{
    if (!h || !h->win)
        return;
    bool same = h->shown && h->target == target && h->pct == pct && h->muted == muted;
    h->target = target;
    h->pct = pct;
    h->muted = muted;
    if (!h->shown) {
        place(h);
        XMapRaised(h->dpy, h->win);
        h->shown = true;
    }
    if (!same)
        draw(h);
    arm_hide(h);
}

void hud_set_lift(Hud *h, int px)
{
    if (!h || !h->win || h->drag || h->lift == px)
        return;
    h->lift = px;
    if (h->shown) {
        place(h);
        XFlush(h->dpy);
    }
}

static int key_target(Hud *h, int code)
{
    switch (XkbKeycodeToKeysym(h->dpy, (KeyCode)code, 0, 0)) {
    case XF86XK_AudioRaiseVolume:
    case XF86XK_AudioLowerVolume:
    case XF86XK_AudioMute:
        return HUD_VOLUME;
    case XF86XK_MonBrightnessUp:
    case XF86XK_MonBrightnessDown:
        return HUD_BRIGHTNESS;
    default:
        return 0;
    }
}

static void pointer_set(Hud *h, int x)
{
    int pct = (int)lround(tt_clampd((x - BAR_X) * 100.0 / BAR_W, 0.0, 100.0));
    if (h->set && (pct != h->pct || h->muted))
        h->set(h->target, pct, h->user);
}

static void pointer_event(Hud *h, XEvent *ev)
{
    if (!h->shown)
        return;
    switch (ev->type) {
    case ButtonPress:
        if (ev->xbutton.button == Button1) {
            if (ev->xbutton.x < ICON_W) {
                if (h->set && h->target == HUD_VOLUME)
                    h->set(h->target, -1, h->user);
                break;
            }
            h->drag = true;
            draw(h);
            pointer_set(h, ev->xbutton.x);
        } else if (ev->xbutton.button == Button4 || ev->xbutton.button == Button5) {
            int pct = h->pct + (ev->xbutton.button == Button4 ? 1 : -1);   /* fine steps */
            if (h->set && pct >= 0 && pct <= 100)
                h->set(h->target, pct, h->user);
        }
        break;
    case MotionNotify:
        while (XCheckTypedWindowEvent(h->dpy, h->win, MotionNotify, ev))
            ;                             /* only the newest position matters */
        if (h->drag)
            pointer_set(h, ev->xmotion.x);
        break;
    case ButtonRelease:
        if (ev->xbutton.button == Button1 && h->drag) {
            h->drag = false;
            draw(h);
        }
        break;
    }
    arm_hide(h);                          /* stay while the pointer is busy here */
}

static gboolean x_cb(gint fd, GIOCondition cond, gpointer data)
{
    (void)fd;
    Hud *h = data;
    if (cond & (G_IO_HUP | G_IO_ERR)) {
        h->src = 0;
        return G_SOURCE_REMOVE;
    }
    while (XPending(h->dpy) > 0) {
        XEvent ev;
        XNextEvent(h->dpy, &ev);
        if (ev.type == Expose && ev.xexpose.count == 0 && h->shown) {
            draw(h);
        } else if (ev.type == ButtonPress || ev.type == ButtonRelease || ev.type == MotionNotify) {
            pointer_event(h, &ev);
        } else if (ev.type == MappingNotify) {
            XRefreshKeyboardMapping(&ev.xmapping);
        } else if (ev.type == GenericEvent && ev.xcookie.extension == h->xi_op &&
                   XGetEventData(h->dpy, &ev.xcookie)) {
            int type = ev.xcookie.evtype;
            int t = key_target(h, ((XIRawEvent *)ev.xcookie.data)->detail);
            XFreeEventData(h->dpy, &ev.xcookie);
            if (t && h->cb)
                h->cb(t, type == XI_RawKeyPress, h->user);
        }
    }
    return G_SOURCE_CONTINUE;
}

Hud *hud_new(const Config *cfg, HudKeyCallback cb, HudSetCallback set, void *user)
{
    Hud *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    h->cfg = cfg;
    h->cb = cb;
    h->set = set;
    h->user = user;
    h->dpy = XOpenDisplay(NULL);
    if (!h->dpy)
        return h;
    int scr = DefaultScreen(h->dpy);
    Window root = RootWindow(h->dpy, scr);

    XVisualInfo vi;
    if (XMatchVisualInfo(h->dpy, scr, 32, TrueColor, &vi)) {
        h->cmap = XCreateColormap(h->dpy, root, vi.visual, AllocNone);
        XSetWindowAttributes at;
        memset(&at, 0, sizeof(at));
        at.override_redirect = True;
        at.colormap = h->cmap;
        at.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask;
        at.cursor = h->hand = XCreateFontCursor(h->dpy, XC_hand2);
        h->win = XCreateWindow(h->dpy, root, 0, 0, W, H, 0, 32, InputOutput, vi.visual,
                               CWOverrideRedirect | CWColormap | CWBackPixel | CWBorderPixel |
                                   CWEventMask | CWCursor, &at);
        XStoreName(h->dpy, h->win, "touchtamer-osd");
        XClassHint ch = {"touchtamer-osd", "TouchTamer"};
        XSetClassHint(h->dpy, h->win, &ch);
        Atom dock = XInternAtom(h->dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
        XChangeProperty(h->dpy, h->win, XInternAtom(h->dpy, "_NET_WM_WINDOW_TYPE", False),
                        XA_ATOM, 32, PropModeReplace, (unsigned char *)&dock, 1);
        glass_set_blur(h->dpy, h->win, W, H, (int)RADIUS);
        h->surf = cairo_xlib_surface_create(h->dpy, h->win, vi.visual, W, H);
    }

    int ev, err, maj = 2, min = 2;
    if (XQueryExtension(h->dpy, "XInputExtension", &h->xi_op, &ev, &err) &&
        XIQueryVersion(h->dpy, &maj, &min) == Success) {
        unsigned char bits[XIMaskLen(XI_LASTEVENT)] = {0};
        XISetMask(bits, XI_RawKeyPress);
        XISetMask(bits, XI_RawKeyRelease);
        XIEventMask mask = {XIAllMasterDevices, sizeof(bits), bits};
        XISelectEvents(h->dpy, root, &mask, 1);
    }
    h->src = g_unix_fd_add(ConnectionNumber(h->dpy), G_IO_IN | G_IO_HUP | G_IO_ERR, x_cb, h);
    XFlush(h->dpy);
    return h;
}

void hud_free(Hud *h)
{
    if (!h)
        return;
    if (h->timeout)
        g_source_remove(h->timeout);
    if (h->src)
        g_source_remove(h->src);
    if (h->surf)
        cairo_surface_destroy(h->surf);
    if (h->dpy)
        XCloseDisplay(h->dpy);            /* frees window and colormap */
    free(h);
}
