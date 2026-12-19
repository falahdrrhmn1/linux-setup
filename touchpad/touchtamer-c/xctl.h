#ifndef XCTL_H
#define XCTL_H

#include <X11/Xlib.h>
#include <gio/gio.h>
#include <stdbool.h>

#include "touchtamer.h"

typedef struct {
    Display *dpy;
    Window root;
    int screen_w;
    int screen_h;
    Window win;
    Window wid;
    double want_x;
    double want_y;
    double want_cx;
    double want_cy;
    double frame_w;
    double frame_h;
    double px_per_count;
    double grab_px;
    double grab_py;
    double grab_wx;
    double grab_wy;
    bool wm_grab;
    Atom atom_moveresize;
    Atom atom_state;
    Atom atom_active;
    Atom atom_max_h;
    Atom atom_max_v;
    Atom atom_dock;
    Atom atom_desktop;
    Atom atom_fullscreen;
    GDBusConnection *bus;
} WindowMover;

void mover_init(WindowMover *m, Display *dpy);
bool mover_begin(WindowMover *m, double px_per_count);
void mover_move(WindowMover *m, double dx, double dy);
void mover_end(WindowMover *m);

typedef struct {
    Display *dpy;
    Window root;
    Atom atom_moveresize;
    Atom atom_state;
    Atom atom_active;
    Atom atom_max_h;
    Atom atom_max_v;
    Atom atom_dock;
    Atom atom_desktop;
    Atom atom_fullscreen;
    double busy_until;
} WindowSizer;

void sizer_init(WindowSizer *s, Display *dpy);
void sizer_step_size(WindowSizer *s, int step);
void sizer_adjust_width(WindowSizer *s, int delta);

typedef struct {
    Display *dpy;
    int devid;
    Atom prop;
    Atom ptype;
    int pformat;
    bool can_set;
    bool enabled;
    bool disabled;
    long original[3];
} ScrollGuard;

void guard_init(ScrollGuard *g, Display *dpy, const char *device_name,
                int enabled);
void guard_disable(ScrollGuard *g);
void guard_restore(ScrollGuard *g);

typedef struct {
    Display *dpy;
    bool want_ctrl;
    bool want_alt;
    bool want_shift;
    KeyCode ctrl[2];
    KeyCode alt[2];
    KeyCode shift[2];
} ModifierState;

void modifiers_init(ModifierState *m, Display *dpy, const char *names);
bool modifiers_down(ModifierState *m);

#endif
