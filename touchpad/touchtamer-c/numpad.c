/* Touchpad number keys, see numpad.h. */
#include "numpad.h"

#include <X11/Xatom.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *const numpad_labels[NUMPAD_CELLS] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", ".", "0", "⌫"};

static const KeySym cell_keysyms[NUMPAD_CELLS] = {
    XK_1, XK_2, XK_3, XK_4, XK_5, XK_6, XK_7, XK_8, XK_9,
    XK_period, XK_0, XK_BackSpace};

#define TAP_MAX_S 0.35       /* longer touches are not taps                 */
#define TAP_MAX_MOVE 0.06    /* fraction of the touchpad width               */
#define LOCK_IDLE_S 120      /* lock ends by itself after this long unused   */

/* ---------- pure tap recogniser ---------- */

void numpad_tap_init(NumpadTap *t, int x_max, int y_max)
{
    memset(t, 0, sizeof(*t));
    t->x_max = x_max > 0 ? x_max : 1;
    t->y_max = y_max > 0 ? y_max : 1;
}

int numpad_cell(const NumpadTap *t, int x, int y)
{
    int col = (int)((long)x * 3 / (t->x_max + 1));
    int row = (int)((long)y * 4 / (t->y_max + 1));
    if (col < 0) col = 0;
    if (col > 2) col = 2;
    if (row < 0) row = 0;
    if (row > 3) row = 3;
    return row * 3 + col;
}

static void track(NumpadTap *t, const Contact *c, int n)
{
    for (int k = 0; k < n; k++) {
        int j = 0;
        while (j < t->nids && t->ids[j] != c[k].id)
            j++;
        if (j == t->nids) {
            if (t->nids == 2) {           /* a third finger: not a tap */
                t->state = 2;
                return;
            }
            t->ids[j] = c[k].id;
            t->sx[j] = c[k].x;
            t->sy[j] = c[k].y;
            t->nids++;
        }
        t->lx[j] = c[k].x;
        t->ly[j] = c[k].y;
    }
}

int numpad_tap_on_frame(NumpadTap *t, const Contact *c, int n, double now,
                        bool (*armed)(void *), void *user, bool *touch_started)
{
    if (touch_started)
        *touch_started = false;
    if (n == 0) {
        int result = -1;
        if (t->state == 1 && now - t->t0 <= TAP_MAX_S) {
            int move = 0;
            for (int j = 0; j < t->nids; j++) {
                int dx = abs(t->lx[j] - t->sx[j]), dy = abs(t->ly[j] - t->sy[j]);
                if (dx > move) move = dx;
                if (dy > move) move = dy;
            }
            if (move <= TAP_MAX_MOVE * t->x_max) {
                if (t->maxn == 1)
                    result = numpad_cell(t, t->sx[0], t->sy[0]);
                else if (t->maxn == 2)
                    result = NUMPAD_TOGGLE_LOCK;
            }
        }
        t->state = 0;
        return result;
    }
    if (t->state == 0) {
        if (n <= 2 && armed && armed(user)) {
            t->state = 1;
            t->nids = 0;
            t->maxn = 0;
            t->t0 = now;
            if (touch_started)
                *touch_started = true;
        } else {
            t->state = 2;                 /* began without the keys: never a number */
        }
    }
    if (t->state == 1) {
        if (n > t->maxn)
            t->maxn = n;
        if (n > 2)
            t->state = 2;
        else
            track(t, c, n);
    }
    return -1;
}

/* ---------- X side ---------- */

static void tap_state_path(char *buf, size_t n)
{
    const char *h = getenv("HOME");
    snprintf(buf, n, "%s/.cache/touchtamer/tap-original", (h && h[0]) ? h : ".");
}

static int xi_device_by_name(Display *dpy, const char *name)
{
    int ndev = 0, found = -1;
    XIDeviceInfo *info = XIQueryDevice(dpy, XIAllDevices, &ndev);
    if (!info)
        return -1;
    for (int i = 0; i < ndev; i++)
        if (info[i].name && strcmp(info[i].name, name) == 0) {
            found = info[i].deviceid;
            break;
        }
    XIFreeDeviceInfo(info);
    return found;
}

static bool tap_get(Numpad *np, unsigned char *val)
{
    unsigned char *data = NULL;
    Atom type = None;
    int fmt = 0;
    unsigned long nitems = 0, after = 0;
    if (np->devid < 0)
        return false;
    int rc = XIGetProperty(np->dpy, np->devid, np->tap_prop, 0, 1, False,
                           AnyPropertyType, &type, &fmt, &nitems, &after, &data);
    bool ok = rc == Success && data && fmt == 8 && nitems >= 1;
    if (ok) {
        *val = data[0];
        np->tap_type = type;
    }
    if (data)
        XFree(data);
    return ok;
}

static void tap_set(Numpad *np, unsigned char val)
{
    if (!np->tap_can)
        return;
    XIChangeProperty(np->dpy, np->devid, np->tap_prop, np->tap_type, 8,
                     PropModeReplace, &val, 1);
    XFlush(np->dpy);
}

static void tap_disable(Numpad *np)
{
    if (!np->tap_can || np->tap_off || !np->tap_orig)
        return;
    char dir[1024], path[1024];
    const char *h = getenv("HOME");
    snprintf(dir, sizeof(dir), "%s/.cache/touchtamer", (h && h[0]) ? h : ".");
    mkdir(dir, 0755);
    tap_state_path(path, sizeof(path));
    FILE *fh = fopen(path, "w");          /* crash recovery: restored at next start */
    if (fh) {
        fprintf(fh, "%d", np->tap_orig);
        fclose(fh);
    }
    tap_set(np, 0);
    np->tap_off = true;
}

static void tap_restore(Numpad *np)
{
    if (!np->tap_off)
        return;
    tap_set(np, np->tap_orig);
    np->tap_off = false;
    char path[1024];
    tap_state_path(path, sizeof(path));
    unlink(path);
}

/* Select only the XI raw key events we currently need (none while idle). */
static void update_raw(Numpad *np)
{
    bool any_rep = false;
    for (int i = 0; i < 4; i++)
        any_rep |= np->repressed[i];
    int want = 0;
    if (np->session || any_rep)
        want |= 1;                        /* release: gesture keys let go */
    if (np->locked)
        want |= 2;                        /* press: Enter leaves lock mode */
    if (np->xi_opcode < 0 || want == np->raw_mask)
        return;
    unsigned char bits[XIMaskLen(XI_LASTEVENT)];
    memset(bits, 0, sizeof(bits));
    if (want & 1)
        XISetMask(bits, XI_RawKeyRelease);
    if (want & 2)
        XISetMask(bits, XI_RawKeyPress);
    XIEventMask mask = {XIAllDevices, sizeof(bits), bits};
    XISelectEvents(np->dpy, np->root, &mask, 1);
    XFlush(np->dpy);
    np->raw_mask = want;
}

static const unsigned int lock_mods[4] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};

static void grab_esc(Numpad *np, bool on)
{
    if (!np->esc || np->esc_grabbed == on)
        return;
    for (int i = 0; i < 4; i++) {
        if (on)
            XGrabKey(np->dpy, np->esc, lock_mods[i], np->root, False,
                     GrabModeAsync, GrabModeAsync);
        else
            XUngrabKey(np->dpy, np->esc, lock_mods[i], np->root);
    }
    XSync(np->dpy, False);                /* a BadAccess is ignored by the handler */
    np->esc_grabbed = on;
}

static bool armed_cb(void *user)
{
    Numpad *np = user;
    return np->locked || (np->modstate && modifiers_down(np->modstate));
}

static void end_session(Numpad *np)
{
    if (!np->session || np->locked)
        return;
    np->session = false;
    tap_restore(np);
    numpanel_hide(np->panel);
    update_raw(np);
    tt_log(np->cfg, "numpad end");
}

static void unlock(Numpad *np)
{
    if (!np->locked)
        return;
    np->locked = false;
    if (np->idle_timeout) {
        g_source_remove(np->idle_timeout);
        np->idle_timeout = 0;
    }
    grab_esc(np, false);
    tt_log(np->cfg, "numpad unlock");
    if (np->modstate && modifiers_down(np->modstate))
        numpanel_show(np->panel, false);  /* keys still held: plain session */
    else
        end_session(np);
    update_raw(np);
}

static gboolean idle_cb(gpointer data)
{
    Numpad *np = data;
    np->idle_timeout = 0;
    unlock(np);
    return G_SOURCE_REMOVE;
}

static void touch_idle(Numpad *np)
{
    if (!np->locked)
        return;
    if (np->idle_timeout)
        g_source_remove(np->idle_timeout);
    np->idle_timeout = g_timeout_add_seconds(LOCK_IDLE_S, idle_cb, np);
}

static void lock(Numpad *np)
{
    if (np->locked)
        return;
    np->locked = true;
    np->session = true;
    tap_disable(np);
    grab_esc(np, true);
    numpanel_show(np->panel, true);
    touch_idle(np);
    update_raw(np);
    tt_log(np->cfg, "numpad lock");
}

static void type_cell(Numpad *np, int cell)
{
    KeyCode key = np->keys[cell];
    if (!key)
        return;
    /* While Ctrl+Shift are held, lift them for this one key so the app gets a
     * plain digit, then press them again because they are still held. */
    char keys[32];
    XQueryKeymap(np->dpy, keys);
    bool down[4];
    for (int i = 0; i < 4; i++) {
        KeyCode k = np->mods[i];
        down[i] = k && (keys[k / 8] & (1 << (k % 8)));
        if (down[i])
            XTestFakeKeyEvent(np->dpy, k, False, CurrentTime);
    }
    XTestFakeKeyEvent(np->dpy, key, True, CurrentTime);
    XTestFakeKeyEvent(np->dpy, key, False, CurrentTime);
    for (int i = 0; i < 4; i++)
        if (down[i]) {
            XTestFakeKeyEvent(np->dpy, np->mods[i], True, CurrentTime);
            np->repressed[i] = true;
        }
    XFlush(np->dpy);
    numpanel_hit(np->panel, cell);
    touch_idle(np);
}

void numpad_init(Numpad *np, Display *dpy, const Config *cfg,
                 const char *touchpad_name, int x_max, int y_max,
                 ModifierState *mods)
{
    memset(np, 0, sizeof(*np));
    np->dpy = dpy;
    np->root = DefaultRootWindow(dpy);
    np->cfg = cfg;
    np->enabled = cfg->numpad != 0 && touchpad_name && touchpad_name[0];
    np->modstate = mods;
    np->xi_opcode = -1;
    np->devid = -1;
    numpad_tap_init(&np->tap, x_max, y_max);
    if (!np->enabled)
        return;

    int ev, err;
    if (!XQueryExtension(dpy, "XInputExtension", &np->xi_opcode, &ev, &err))
        np->xi_opcode = -1;
    np->xtest_kbd = xi_device_by_name(dpy, "Virtual core XTEST keyboard");
    const char *modnames[4] = {"Control_L", "Control_R", "Shift_L", "Shift_R"};
    for (int i = 0; i < 4; i++)
        np->mods[i] = XKeysymToKeycode(dpy, XStringToKeysym(modnames[i]));
    for (int i = 0; i < NUMPAD_CELLS; i++)
        np->keys[i] = XKeysymToKeycode(dpy, cell_keysyms[i]);
    np->esc = XKeysymToKeycode(dpy, XK_Escape);
    np->ret = XKeysymToKeycode(dpy, XK_Return);
    np->kp_enter = XKeysymToKeycode(dpy, XK_KP_Enter);

    np->tap_prop = XInternAtom(dpy, "libinput Tapping Enabled", False);
    np->devid = xi_device_by_name(dpy, touchpad_name);

    /* a previous run died with tapping switched off: switch it back on */
    char path[1024];
    tap_state_path(path, sizeof(path));
    FILE *fh = fopen(path, "r");
    if (fh) {
        int v = -1;
        unsigned char cur;
        if (fscanf(fh, "%d", &v) == 1 && (v == 0 || v == 1) && tap_get(np, &cur)) {
            np->tap_can = true;
            tap_set(np, (unsigned char)v);
        }
        fclose(fh);
        unlink(path);
    }
    unsigned char cur = 0;
    if (tap_get(np, &cur)) {
        np->tap_can = true;
        np->tap_orig = cur;
    }
    np->panel = numpanel_new(dpy, numpad_labels);
}

void numpad_frame(Numpad *np, const Contact *c, int n, double now)
{
    if (!np->enabled)
        return;
    bool started = false;
    int r = numpad_tap_on_frame(&np->tap, c, n, now, armed_cb, np, &started);
    if (started && !np->session) {
        np->session = true;
        tap_disable(np);          /* the tap must not click */
        numpanel_show(np->panel, np->locked);
        update_raw(np);           /* learn when Ctrl/Shift are released */
        tt_log(np->cfg, "numpad start");
    }
    if (r == NUMPAD_TOGGLE_LOCK) {
        if (np->locked)
            unlock(np);
        else
            lock(np);
    } else if (r >= 0) {
        type_cell(np, r);
    }
}

static int mod_index(const Numpad *np, int keycode)
{
    for (int i = 0; i < 4; i++)
        if (np->mods[i] && np->mods[i] == keycode)
            return i;
    return -1;
}

bool numpad_xevent(Numpad *np, XEvent *ev)
{
    if (!np->enabled)
        return false;
    if (numpanel_xevent(np->panel, ev))
        return true;
    if (ev->type == KeyPress && np->locked && ev->xkey.keycode == np->esc) {
        unlock(np);                       /* Esc: leave number mode only */
        return true;
    }
    if (ev->type != GenericEvent || ev->xcookie.extension != np->xi_opcode)
        return false;
    if (!XGetEventData(np->dpy, &ev->xcookie))
        return false;
    XIRawEvent *re = ev->xcookie.data;
    bool real = re->sourceid != np->xtest_kbd;
    if (ev->xcookie.evtype == XI_RawKeyPress && real && np->locked &&
        (re->detail == np->ret || re->detail == np->kp_enter)) {
        unlock(np);                       /* Enter reaches the app and leaves */
    } else if (ev->xcookie.evtype == XI_RawKeyRelease && real) {
        int i = mod_index(np, re->detail);
        if (i >= 0) {
            /* the real key went up: drop our synthetic copy so nothing sticks */
            if (np->repressed[i]) {
                XTestFakeKeyEvent(np->dpy, np->mods[i], False, CurrentTime);
                np->repressed[i] = false;
                XFlush(np->dpy);
            }
            end_session(np);              /* no-op while locked */
        }
    }
    XFreeEventData(np->dpy, &ev->xcookie);
    update_raw(np);
    return true;
}

void numpad_shutdown(Numpad *np)
{
    if (!np->enabled)
        return;
    np->locked = false;
    if (np->idle_timeout) {
        g_source_remove(np->idle_timeout);
        np->idle_timeout = 0;
    }
    grab_esc(np, false);
    end_session(np);
    for (int i = 0; i < 4; i++)
        if (np->repressed[i]) {
            XTestFakeKeyEvent(np->dpy, np->mods[i], False, CurrentTime);
            np->repressed[i] = false;
        }
    np->session = false;
    update_raw(np);
    numpanel_free(np->panel);
    np->panel = NULL;
    XFlush(np->dpy);
}
