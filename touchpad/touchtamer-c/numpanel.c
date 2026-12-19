/* Number-key panel, Xlib + cairo. See numpanel.h. */
#include "numpanel.h"

#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/shape.h>
#include <cairo/cairo-xlib.h>
#include <glib.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CELL_W 56
#define CELL_H 44
#define PAD 12
#define RADIUS 16.0
#define DOCK_CLEARANCE 74   /* px from the screen bottom: above the dock */
#define HIT_MS 170

struct NumPanel {
    Display *dpy;
    Window win;
    Colormap cmap;
    cairo_surface_t *surf;
    int w, h;
    const char *const *labels;
    bool shown;
    bool locked;
    int hit;
    guint hit_timeout;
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

static void draw(NumPanel *p)
{
    if (!p->shown)
        return;
    cairo_t *cr = cairo_create(p->surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    /* glass: light tint over Compiz blur, thin edge (blue when locked) */
    rounded(cr, 0.5, 0.5, p->w - 1, p->h - 1, RADIUS);
    cairo_set_source_rgba(cr, 0.08, 0.08, 0.10, 0.38);
    cairo_fill_preserve(cr);
    if (p->locked)
        cairo_set_source_rgba(cr, 0.31, 0.63, 1.0, 0.85);
    else
        cairo_set_source_rgba(cr, 1, 1, 1, 0.16);
    cairo_set_line_width(cr, p->locked ? 1.6 : 1.0);
    cairo_stroke(cr);

    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 19);
    for (int i = 0; i < 12; i++) {
        double cx = PAD + (i % 3) * CELL_W + CELL_W / 2.0;
        double cy = PAD + (i / 3) * CELL_H + CELL_H / 2.0;
        if (i == p->hit) {
            cairo_arc(cr, cx, cy, 18, 0, 2 * M_PI);
            cairo_set_source_rgba(cr, 0.31, 0.63, 1.0, 0.90);
            cairo_fill(cr);
        }
        cairo_set_source_rgba(cr, 1, 1, 1, i == p->hit ? 1.0 : 0.88);
        if (i == 11) {                    /* Backspace: drawn, fonts may lack U+232B */
            cairo_set_line_width(cr, 1.6);
            cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
            cairo_move_to(cr, cx - 11, cy);
            cairo_line_to(cr, cx - 4, cy - 7);
            cairo_line_to(cr, cx + 11, cy - 7);
            cairo_line_to(cr, cx + 11, cy + 7);
            cairo_line_to(cr, cx - 4, cy + 7);
            cairo_close_path(cr);
            cairo_move_to(cr, cx + 0.5, cy - 3);
            cairo_line_to(cr, cx + 6.5, cy + 3);
            cairo_move_to(cr, cx + 6.5, cy - 3);
            cairo_line_to(cr, cx + 0.5, cy + 3);
            cairo_stroke(cr);
            continue;
        }
        cairo_text_extents_t te;
        cairo_text_extents(cr, p->labels[i], &te);
        cairo_move_to(cr, cx - te.width / 2 - te.x_bearing, cy - te.height / 2 - te.y_bearing);
        cairo_show_text(cr, p->labels[i]);
    }
    cairo_destroy(cr);
    cairo_surface_flush(p->surf);
    XFlush(p->dpy);
}

/* Blur region following the rounded corners: a middle band plus 2 px steps
 * (a plain plus shape leaves sharp, unblurred squares in the corners). */
void glass_set_blur(Display *dpy, Window win, int w, int h, int r)
{
    long d[2 + 6 * 34];
    int n = 0;
    d[0] = 4;
    d[1] = 0;
    for (int y = 0; y <= r && n < 34; y += 2) {
        double dy = r - (y + 1.0);
        int in = y >= r ? 0 : (int)ceil(r - sqrt((double)r * r - dy * dy));
        long *q = d + 2 + 6 * n++;
        q[0] = 5; q[1] = in;     q[2] = y;
        q[3] = 5; q[4] = w - in; q[5] = h - y;
    }
    XChangeProperty(dpy, win, XInternAtom(dpy, "_COMPIZ_WM_WINDOW_BLUR", False),
                    XA_INTEGER, 32, PropModeReplace, (unsigned char *)d, 2 + 6 * n);
}

NumPanel *numpanel_new(Display *dpy, const char *const labels[12])
{
    XVisualInfo vi;
    int scr = DefaultScreen(dpy);
    if (!XMatchVisualInfo(dpy, scr, 32, TrueColor, &vi))
        return NULL;                      /* no compositing visual: no panel */

    NumPanel *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->dpy = dpy;
    p->labels = labels;
    p->hit = -1;
    p->w = 2 * PAD + 3 * CELL_W;
    p->h = 2 * PAD + 4 * CELL_H;

    Window root = RootWindow(dpy, scr);
    p->cmap = XCreateColormap(dpy, root, vi.visual, AllocNone);
    XSetWindowAttributes at;
    memset(&at, 0, sizeof(at));
    at.override_redirect = True;
    at.colormap = p->cmap;
    at.background_pixel = 0;
    at.border_pixel = 0;
    at.event_mask = ExposureMask;
    p->win = XCreateWindow(dpy, root, 0, 0, p->w, p->h, 0, 32, InputOutput, vi.visual,
                           CWOverrideRedirect | CWColormap | CWBackPixel | CWBorderPixel |
                               CWEventMask, &at);
    XStoreName(dpy, p->win, "touchtamer-numpad");
    XClassHint ch = {"touchtamer-numpad", "TouchTamer"};
    XSetClassHint(dpy, p->win, &ch);
    Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    /* Dock type: no Compiz open/close animation (instant), blur still applies */
    Atom notif = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DOCK", False);
    XChangeProperty(dpy, p->win, type, XA_ATOM, 32, PropModeReplace, (unsigned char *)&notif, 1);
    XShapeCombineRectangles(dpy, p->win, ShapeInput, 0, 0, NULL, 0, ShapeSet, 0); /* click-through */
    glass_set_blur(dpy, p->win, p->w, p->h, (int)RADIUS);
    p->surf = cairo_xlib_surface_create(dpy, p->win, vi.visual, p->w, p->h);

    /* warm up fontconfig now, so the first show is instant */
    cairo_surface_t *tmp = cairo_image_surface_create(CAIRO_FORMAT_A8, 8, 8);
    cairo_t *cr = cairo_create(tmp);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 19);
    cairo_move_to(cr, 0, 8);
    cairo_show_text(cr, "0123456789.⌫");
    cairo_destroy(cr);
    cairo_surface_destroy(tmp);
    XFlush(dpy);
    return p;
}

void numpanel_show(NumPanel *p, bool locked)
{
    if (!p)
        return;
    bool changed = p->locked != locked;
    p->locked = locked;
    if (!p->shown) {
        int scr = DefaultScreen(p->dpy);
        int sw = DisplayWidth(p->dpy, scr), sh = DisplayHeight(p->dpy, scr);
        XMoveWindow(p->dpy, p->win, (sw - p->w) / 2, sh - DOCK_CLEARANCE - p->h);
        XMapRaised(p->dpy, p->win);
        p->shown = true;
        draw(p);                          /* Expose redraws too */
    } else if (changed) {
        draw(p);
    }
    XFlush(p->dpy);
}

static gboolean unhit_cb(gpointer data)
{
    NumPanel *p = data;
    p->hit_timeout = 0;
    p->hit = -1;
    draw(p);
    return G_SOURCE_REMOVE;
}

void numpanel_hit(NumPanel *p, int cell)
{
    if (!p || cell < 0 || cell > 11)
        return;
    p->hit = cell;
    draw(p);
    if (p->hit_timeout)
        g_source_remove(p->hit_timeout);
    p->hit_timeout = g_timeout_add(HIT_MS, unhit_cb, p);
}

void numpanel_hide(NumPanel *p)
{
    if (!p || !p->shown)
        return;
    if (p->hit_timeout) {
        g_source_remove(p->hit_timeout);
        p->hit_timeout = 0;
    }
    p->hit = -1;
    p->shown = false;
    XUnmapWindow(p->dpy, p->win);
    XFlush(p->dpy);
}

bool numpanel_xevent(NumPanel *p, XEvent *ev)
{
    if (!p || ev->xany.window != p->win)
        return false;
    if (ev->type == Expose && ev->xexpose.count == 0)
        draw(p);
    return true;
}

int numpanel_height(const NumPanel *p)
{
    return p && p->shown ? p->h : 0;
}

void numpanel_free(NumPanel *p)
{
    if (!p)
        return;
    if (p->hit_timeout)
        g_source_remove(p->hit_timeout);
    cairo_surface_destroy(p->surf);
    XDestroyWindow(p->dpy, p->win);
    XFreeColormap(p->dpy, p->cmap);
    free(p);
}
