#ifndef NUMPAD_H
#define NUMPAD_H

#include "numpanel.h"
#include "touchtamer.h"
#include "xctl.h"

#include <X11/Xlib.h>
#include <glib.h>

/* Touchpad number keys.
 *   Hold the gesture keys (Ctrl+Shift) + tap with one finger  -> type a number
 *   Hold the gesture keys + tap with two fingers               -> lock number mode
 *   Locked: tap with one finger (no keys needed); Esc leaves (swallowed),
 *   Enter leaves and still reaches the app; two-finger tap toggles it off too.
 * The touchpad is a 3x4 phone-style grid:
 *     1 2 3 / 4 5 6 / 7 8 9 / . 0 <-(Backspace)
 */
#define NUMPAD_CELLS 12
#define NUMPAD_TOGGLE_LOCK 100
extern const char *const numpad_labels[NUMPAD_CELLS];

/* Pure tap recogniser (no X), so it can be tested on its own. */
typedef struct {
    int x_max, y_max;
    int state; /* 0 idle, 1 tracking an armed touch, 2 ignore until all fingers up */
    int maxn;
    int ids[2];
    int sx[2], sy[2], lx[2], ly[2];
    int nids;
    double t0;
} NumpadTap;

void numpad_tap_init(NumpadTap *t, int x_max, int y_max);
/* armed() is asked once, when a touch starts. Returns a cell 0..11 for a
 * one-finger tap, NUMPAD_TOGGLE_LOCK for a two-finger tap, -1 otherwise.
 * *touch_started is set when an armed touch begins. */
int numpad_tap_on_frame(NumpadTap *t, const Contact *c, int n, double now,
                        bool (*armed)(void *), void *user, bool *touch_started);
int numpad_cell(const NumpadTap *t, int x, int y);

typedef struct {
    Display *dpy;
    Window root;
    bool enabled;
    int xi_opcode;
    int xtest_kbd;      /* device id of "Virtual core XTEST keyboard" */
    int devid;          /* touchpad XI device */
    Atom tap_prop;
    Atom tap_type;
    bool tap_can;
    unsigned char tap_orig;
    bool tap_off;
    bool session;       /* gesture keys held, or locked */
    bool locked;
    bool esc_grabbed;
    int raw_mask;       /* XI raw events currently selected */
    guint idle_timeout;
    KeyCode mods[4];    /* Control_L, Control_R, Shift_L, Shift_R */
    bool repressed[4];  /* modifier pressed again through XTest */
    KeyCode keys[NUMPAD_CELLS];
    KeyCode esc, ret, kp_enter;
    NumpadTap tap;
    ModifierState *modstate;
    NumPanel *panel;
    const Config *cfg;
} Numpad;

void numpad_init(Numpad *np, Display *dpy, const Config *cfg,
                 const char *touchpad_name, int x_max, int y_max,
                 ModifierState *mods);
/* Feed every touchpad frame. */
void numpad_frame(Numpad *np, const Contact *c, int n, double now);
/* Feed X events; returns true when the event was used (Esc in lock mode,
 * panel redraw, raw key events). */
bool numpad_xevent(Numpad *np, XEvent *ev);
/* Restore tapping, release synthetic modifiers, drop grabs (on quit). */
void numpad_shutdown(Numpad *np);

#endif
