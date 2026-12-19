/* TouchTamer for Linux - C port. Single process, event driven. */
#include "touchtamer.h"

#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <fcntl.h>
#include <glob.h>
#include <glib-unix.h>
#include <glib.h>
#include <linux/input.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "hud.h"
#include "numpad.h"
#include "level.h"
#include "xctl.h"

#define VERSION "1.1"

enum { HK_NONE = 0, HK_UP, HK_DOWN, HK_LEFT, HK_RIGHT };

typedef struct {
    int fd;
    char name[256];
    int x_max;
    int y_max;
    int current_slot;
    struct {
        int id;
        int x;
        int y;
        unsigned have;
    } slots[64];
} Reader;

typedef struct {
    Config cfg;
    Hud *hud;
    Level *level;
    Display *dpy;
    Window root;

    Reader reader;
    bool have_reader;

    PadGesture pad;
    MoveGesture mvg;
    ModifierState mod;
    ScrollGuard guard;
    WindowMover mover;
    WindowSizer sizer;
    Numpad numpad;

    bool suppress;
    bool stopping;
    GMainLoop *loop;

    guint src_evdev;
    guint src_xfd;
    guint src_sigint;
    guint src_sigterm;
    guint src_key;

    /* Fn volume / brightness key being followed */
    int key_target, key_pct;
    bool key_muted, key_down, key_shown;
    double key_t0, key_last;

    double last_hotkey;
    int nhk;
    struct {
        KeyCode code;
        int action;
    } hk[4];
    int ngrabs;
    struct {
        KeyCode code;
        unsigned int mods;
    } grabs[16];
} App;

static int lock_fd = -1;

static int x_error_handler(Display *dpy, XErrorEvent *ev)
{
    (void)dpy;
    (void)ev;
    return 0;
}

/* ---------- reader ---------- */

static bool reader_init(Reader *r)
{
    memset(r, 0, sizeof(*r));
    r->fd = -1;

    glob_t gl;
    if (glob("/dev/input/event*", 0, NULL, &gl) != 0)
        return false;

    int fd = -1;
    for (size_t i = 0; i < gl.gl_pathc; i++) {
        const char *path = gl.gl_pathv[i];
        int f = open(path, O_RDWR | O_NONBLOCK);
        if (f < 0)
            f = open(path, O_RDONLY | O_NONBLOCK);
        if (f < 0)
            continue;
        char name[256];
        memset(name, 0, sizeof(name));
        if (ioctl(f, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            close(f);
            continue;
        }
        if (strstr(name, "Touchpad")) {
            snprintf(r->name, sizeof(r->name), "%s", name);
            fd = f;
            break;
        }
        close(f);
    }
    globfree(&gl);

    if (fd < 0)
        return false;

    r->fd = fd;
    struct input_absinfo abs;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs) == 0)
        r->x_max = abs.maximum;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs) == 0)
        r->y_max = abs.maximum;
    r->current_slot = 0;
    return true;
}

/* ---------- frame handling ---------- */

static void on_level_change(int target, int pct, void *user);
static int osd_lift(App *a);

static void update_suppress(App *a)
{
    bool want = a->pad.active || a->mvg.state != 0;
    if (want && !a->suppress) {
        guard_disable(&a->guard);
        a->suppress = true;
        tt_log(&a->cfg, "gesture start (%s)",
               a->pad.active ? "level" : "move");
    } else if (!want && a->suppress) {
        guard_restore(&a->guard);
        a->suppress = false;
        tt_log(&a->cfg, "gesture end");
    }
}

static void handle_frame(App *a, const Contact *contacts, int n, double now)
{
    if (a->stopping)
        return;

    numpad_frame(&a->numpad, contacts, n, now);
    hud_set_lift(a->hud, osd_lift(a));

    if (a->cfg.level_gesture) {
        bool was_active = a->pad.active;
        /* Ask X whether the gesture keys are held once per two-finger touch,
         * not on every frame: plain two-finger scrolling used to cost one X
         * round trip per frame (~60/s). */
        static int mod_ids[2] = {-1, -1};
        static bool mod_cached = false;
        bool mods = false;
        if (n == 2) {
            if (!(mod_ids[0] == contacts[0].id && mod_ids[1] == contacts[1].id)) {
                mod_ids[0] = contacts[0].id;
                mod_ids[1] = contacts[1].id;
                mod_cached = modifiers_down(&a->mod);
            }
            mods = mod_cached;
        } else {
            mod_ids[0] = mod_ids[1] = -1;
        }
        int target = 0;
        double dy = 0.0;
        bool started = false;
        if (pad_on_frame(&a->pad, contacts, n, mods, &target, &dy, &started)) {
            if (started)
                level_begin(a->level, target);
            if (dy != 0.0 && a->reader.y_max > 0)
                level_add(a->level, target,
                          dy * (double)a->cfg.full_height_pct /
                              (double)a->reader.y_max);
            level_flush(a->level, false);
        }
        if (was_active && !a->pad.active)
            level_flush(a->level, true);
    } else {
        a->pad.active = false;
    }

    if (a->cfg.move_gesture) {
        double mx = 0.0, my = 0.0;
        int kind = move_on_frame(&a->mvg, contacts, n, now, &mx, &my);
        if (kind == MV_STARTED) {
            double xmax = a->reader.x_max > 0 ? (double)a->reader.x_max : 1.0;
            double px_per_count =
                a->mover.screen_w * a->cfg.move_speed_pct / 100.0 / xmax;
            if (!mover_begin(&a->mover, px_per_count))
                a->mvg.state = 0;
        } else if (kind == MV_MOVED) {
            mover_move(&a->mover, mx * a->mover.px_per_count,
                       my * a->mover.px_per_count);
        } else if (kind == MV_ENDED) {
            mover_end(&a->mover);
        }
    }

    update_suppress(a);
}

static void process_event(App *a, const struct input_event *ev)
{
    Reader *r = &a->reader;
    if (ev->type == EV_ABS) {
        switch (ev->code) {
        case ABS_MT_SLOT:
            if (ev->value >= 0 && ev->value < 64)
                r->current_slot = ev->value;
            break;
        case ABS_MT_TRACKING_ID:
            if (ev->value == -1) {
                r->slots[r->current_slot].have = 0;
            } else {
                r->slots[r->current_slot].id = ev->value;
                r->slots[r->current_slot].have |= 1u;
            }
            break;
        case ABS_MT_POSITION_X:
            r->slots[r->current_slot].x = ev->value;
            r->slots[r->current_slot].have |= 2u;
            break;
        case ABS_MT_POSITION_Y:
            r->slots[r->current_slot].y = ev->value;
            r->slots[r->current_slot].have |= 4u;
            break;
        default:
            break;
        }
    } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
        Contact contacts[64];
        int n = 0;
        for (int i = 0; i < 64; i++) {
            if (r->slots[i].have == 7u) {
                contacts[n].id = r->slots[i].id;
                contacts[n].x = r->slots[i].x;
                contacts[n].y = r->slots[i].y;
                n++;
            }
        }
        handle_frame(a, contacts, n, tt_now());
    }
}

static gboolean evdev_cb(gint fd, GIOCondition cond, gpointer data)
{
    (void)cond;
    App *a = data;
    struct input_event buf[128];

    for (;;) {
        ssize_t got = read(fd, buf, sizeof(buf));
        if (got < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (got == 0)
            break;
        size_t count = (size_t)got / sizeof(struct input_event);
        for (size_t i = 0; i < count; i++)
            process_event(a, &buf[i]);
        if ((size_t)got != count * sizeof(struct input_event))
            break;
    }
    return G_SOURCE_CONTINUE;
}

/* ---------- hotkeys ---------- */

static void add_hotkey(App *a, KeySym sym, int action)
{
    KeyCode code = XKeysymToKeycode(a->dpy, sym);
    if (!code || a->nhk >= 4)
        return;
    a->hk[a->nhk].code = code;
    a->hk[a->nhk].action = action;
    a->nhk++;
}

static void hotkeys_setup(App *a)
{
    if (a->cfg.size_hotkeys) {
        add_hotkey(a, XK_Up, HK_UP);
        add_hotkey(a, XK_Down, HK_DOWN);
    }
    if (a->cfg.width_hotkeys) {
        add_hotkey(a, XK_Left, HK_LEFT);
        add_hotkey(a, XK_Right, HK_RIGHT);
    }
    if (a->nhk == 0)
        return;

    XSelectInput(a->dpy, a->root, KeyPressMask);

    unsigned int mods[4] = {Mod1Mask, Mod1Mask | Mod2Mask,
                            Mod1Mask | LockMask,
                            Mod1Mask | Mod2Mask | LockMask};
    for (int i = 0; i < a->nhk; i++) {
        for (int j = 0; j < 4; j++) {
            XGrabKey(a->dpy, a->hk[i].code, mods[j], a->root, False,
                     GrabModeAsync, GrabModeAsync);
            if (a->ngrabs < 16) {
                a->grabs[a->ngrabs].code = a->hk[i].code;
                a->grabs[a->ngrabs].mods = mods[j];
                a->ngrabs++;
            }
        }
    }
    XSync(a->dpy, False);
    tt_log(&a->cfg, "hotkeys ready: %d grabs", a->ngrabs);
}

static void handle_hotkey(App *a, XKeyEvent *ev)
{
    int action = HK_NONE;
    for (int i = 0; i < a->nhk; i++) {
        if (a->hk[i].code == ev->keycode) {
            action = a->hk[i].action;
            break;
        }
    }
    if (action == HK_NONE)
        return;

    double now = tt_now();
    if (now - a->last_hotkey < 0.25)
        return;
    a->last_hotkey = now;

    switch (action) {
    case HK_UP:
        tt_log(&a->cfg, "hotkey up");
        sizer_step_size(&a->sizer, -1);
        break;
    case HK_DOWN:
        tt_log(&a->cfg, "hotkey down");
        sizer_step_size(&a->sizer, 1);
        break;
    case HK_RIGHT:
        tt_log(&a->cfg, "hotkey right");
        sizer_adjust_width(&a->sizer, 40);
        break;
    case HK_LEFT:
        tt_log(&a->cfg, "hotkey left");
        sizer_adjust_width(&a->sizer, -40);
        break;
    default:
        break;
    }
}

static gboolean xfd_cb(gint fd, GIOCondition cond, gpointer data)
{
    (void)fd;
    (void)cond;
    App *a = data;
    while (XPending(a->dpy) > 0) {
        XEvent ev;
        XNextEvent(a->dpy, &ev);
        if (numpad_xevent(&a->numpad, &ev))
            continue;
        if (ev.type == KeyPress)
            handle_hotkey(a, &ev.xkey);
    }
    return G_SOURCE_CONTINUE;
}

/* ---------- level callback ---------- */

/* Keep the level panel clear of the number panel. */
static int osd_lift(App *a)
{
    int h = numpanel_height(a->numpad.panel);
    return h ? h + 12 : 0;
}

static void on_level_change(int target, int pct, void *user)
{
    App *a = user;
    if (a->stopping)
        return;
    bool muted;
    level_get(a->level, target, &muted);
    hud_set_lift(a->hud, osd_lift(a));
    hud_show(a->hud, target, pct, muted);
}

/* ---------- Fn volume / brightness keys ---------- */

#define KEY_TICK_MS 30
#define KEY_SETTLE_S 0.35   /* follow the level this long after the last key */
#define KEY_HOLD_MAX_S 20.0 /* a lost release must not keep us ticking */

static gboolean key_tick_cb(gpointer data)
{
    App *a = data;
    double now = tt_now();
    bool muted;
    int pct = level_get(a->level, a->key_target, &muted);

    /* The key is handled elsewhere (pactl, xfce4-power-manager), so wait for
     * the new value; show the unchanged one if nothing moves (already 0/100). */
    bool changed = pct != a->key_pct || muted != a->key_muted;
    if (changed || a->key_shown || now - a->key_t0 > 0.12) {
        if (changed || !a->key_shown || a->key_down) {
            hud_set_lift(a->hud, osd_lift(a));
            hud_show(a->hud, a->key_target, pct, muted);
        }
        a->key_shown = true;
        a->key_pct = pct;
        a->key_muted = muted;
    }
    if (a->key_down && now - a->key_t0 < KEY_HOLD_MAX_S)
        return G_SOURCE_CONTINUE;
    if (now - a->key_last < KEY_SETTLE_S)
        return G_SOURCE_CONTINUE;
    a->src_key = 0;
    return G_SOURCE_REMOVE;
}

/* Slider on the level panel moved with the pointer. */
static void on_level_pointer(int target, int pct, void *user)
{
    App *a = user;
    bool muted;
    if (a->stopping)
        return;
    level_set(a->level, target, pct);
    int now = level_get(a->level, target, &muted);
    hud_show(a->hud, target, pct < 0 ? now : pct, muted);
}

static void on_level_key(int target, bool down, void *user)
{
    App *a = user;
    if (a->stopping)
        return;
    double now = tt_now();
    a->key_last = now;
    a->key_down = down;
    if (!down)
        return;
    if (!a->src_key || a->key_target != target) {
        a->key_target = target;
        a->key_pct = level_get(a->level, target, &a->key_muted);
        a->key_shown = false;
    }
    a->key_t0 = now;
    if (!a->src_key)
        a->src_key = g_timeout_add(KEY_TICK_MS, key_tick_cb, a);
}

/* ---------- signals ---------- */

static gboolean quit_common(App *a, guint *which)
{
    a->stopping = true;
    if (which)
        *which = 0;
    if (a->loop)
        g_main_loop_quit(a->loop);
    return G_SOURCE_REMOVE;
}

static gboolean quit_int_cb(gpointer data)
{
    App *a = data;
    return quit_common(a, &a->src_sigint);
}

static gboolean quit_term_cb(gpointer data)
{
    App *a = data;
    return quit_common(a, &a->src_sigterm);
}

/* ---------- config helpers for CLI ---------- */

static void config_path(char *buf, size_t n)
{
    const char *h = getenv("HOME");
    snprintf(buf, n, "%s/.config/touchtamer/TouchTamer.ini",
             (h && h[0]) ? h : ".");
}

static int do_check_config(void)
{
    char path[1024];
    Config cfg;
    config_path(path, sizeof(path));
    config_defaults(&cfg);
    config_load(&cfg, path);
    printf("config=%s\n", path);
    printf("level_gesture=%d\n", cfg.level_gesture);
    printf("gesture_mod=%s\n", cfg.gesture_mod);
    printf("full_height_pct=%d\n", cfg.full_height_pct);
    printf("move_gesture=%d\n", cfg.move_gesture);
    printf("move_speed_pct=%d\n", cfg.move_speed_pct);
    printf("size_hotkeys=%d\n", cfg.size_hotkeys);
    printf("width_hotkeys=%d\n", cfg.width_hotkeys);
    printf("hide_after_ms=%d\n", cfg.hide_after_ms);
    printf("alpha=%d\n", cfg.alpha);
    printf("suppress_scroll=%d\n", cfg.suppress_scroll);
    printf("numpad=%d\n", cfg.numpad);
    printf("debug=%d\n", cfg.debug);
    return 0;
}

/* ---------- daemon ---------- */

static int run_daemon(void)
{
    const char *home = getenv("HOME");
    if (!home || !home[0])
        home = ".";

    char cache[512];
    snprintf(cache, sizeof(cache), "%s/.cache/touchtamer", home);
    mkdir(cache, 0755);

    char cpath[1024];
    config_path(cpath, sizeof(cpath));

    App *a = calloc(1, sizeof(App));
    if (!a)
        return 1;
    config_defaults(&a->cfg);
    config_load(&a->cfg, cpath);

    char lockpath[1024];
    snprintf(lockpath, sizeof(lockpath), "%s/touchtamer.lock", cache);
    lock_fd = open(lockpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (lock_fd < 0) {
        perror("touchtamer: lock");
        free(a);
        return 1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        printf("TouchTamer sudah berjalan.\n");
        close(lock_fd);
        lock_fd = -1;
        free(a);
        return 1;
    }

    a->dpy = XOpenDisplay(NULL);
    if (!a->dpy) {
        fprintf(stderr, "touchtamer: cannot open display\n");
        close(lock_fd);
        lock_fd = -1;
        free(a);
        return 1;
    }
    XSetErrorHandler(x_error_handler);
    a->root = DefaultRootWindow(a->dpy);

    a->loop = g_main_loop_new(NULL, FALSE);
    a->hud = hud_new(&a->cfg, on_level_key, on_level_pointer, a);
    a->level = level_new(&a->cfg, on_level_change, a);

    mover_init(&a->mover, a->dpy);
    sizer_init(&a->sizer, a->dpy);
    move_init(&a->mvg);
    pad_init(&a->pad, 0, 0);

    a->have_reader = reader_init(&a->reader);
    if (a->have_reader) {
        pad_init(&a->pad, a->reader.x_max, a->reader.y_max);
        tt_log(&a->cfg, "started device=%s x_max=%d y_max=%d", a->reader.name,
               a->reader.x_max, a->reader.y_max);
    } else {
        fprintf(stderr, "touchpad tidak ditemukan\n");
        tt_log(&a->cfg, "touchpad tidak ditemukan");
    }

    modifiers_init(&a->mod, a->dpy, a->cfg.gesture_mod);
    guard_init(&a->guard, a->dpy,
               a->have_reader ? a->reader.name : NULL, a->cfg.suppress_scroll);
    hotkeys_setup(a);
    numpad_init(&a->numpad, a->dpy, &a->cfg,
                a->have_reader ? a->reader.name : NULL, a->reader.x_max,
                a->reader.y_max, &a->mod);

    if (a->have_reader)
        a->src_evdev = g_unix_fd_add(a->reader.fd, G_IO_IN, evdev_cb, a);
    if (a->nhk > 0 || (a->cfg.numpad && a->have_reader))
        a->src_xfd =
            g_unix_fd_add(ConnectionNumber(a->dpy), G_IO_IN, xfd_cb, a);
    a->src_sigint = g_unix_signal_add(SIGINT, quit_int_cb, a);
    a->src_sigterm = g_unix_signal_add(SIGTERM, quit_term_cb, a);

    g_main_loop_run(a->loop);

    a->stopping = true;
    if (a->src_evdev)
        g_source_remove(a->src_evdev);
    if (a->src_xfd)
        g_source_remove(a->src_xfd);
    if (a->src_key)
        g_source_remove(a->src_key);
    if (a->src_sigint)
        g_source_remove(a->src_sigint);
    if (a->src_sigterm)
        g_source_remove(a->src_sigterm);
    level_flush(a->level, true);
    numpad_shutdown(&a->numpad);
    guard_restore(&a->guard);
    mover_end(&a->mover);

    for (int i = 0; i < a->ngrabs; i++)
        XUngrabKey(a->dpy, a->grabs[i].code, a->grabs[i].mods, a->root);
    XSync(a->dpy, False);

    if (a->have_reader)
        close(a->reader.fd);
    XCloseDisplay(a->dpy);
    for (int i = 0; i < 64; i++) {
        if (!g_main_context_iteration(NULL, FALSE))
            break;
    }
    level_free(a->level);
    hud_free(a->hud);
    g_main_loop_unref(a->loop);
    free(a);

    close(lock_fd);
    lock_fd = -1;
    return 0;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("TouchTamer for Linux %s\n", VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--check-config") == 0)
            return do_check_config();
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("usage: touchtamer [--version|--check-config|--help]\n");
            return 0;
        }
    }
    return run_daemon();
}
