/* TouchTamer C port - shared declarations. */
#ifndef TOUCHTAMER_H
#define TOUCHTAMER_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>
#include <errno.h>

typedef struct {
    int level_gesture;
    char gesture_mod[128];
    int full_height_pct;
    int move_gesture;
    int move_speed_pct;
    int size_hotkeys;
    int width_hotkeys;
    int hide_after_ms;
    int alpha;
    int suppress_scroll;
    int numpad;
    int debug;
} Config;

void config_defaults(Config *cfg);
void config_load(Config *cfg, const char *path);

void tt_log(const Config *cfg, const char *fmt, ...);

typedef struct {
    int id;
    int x;
    int y;
} Contact;

typedef struct {
    int x_max;
    int y_max;
    int deadzone;
    bool active;
    bool moving;
    int ids[8];
    int nids;
    int target;
    double last_y;
} PadGesture;

void pad_init(PadGesture *p, int x_max, int y_max);
bool pad_on_frame(PadGesture *p, const Contact *c, int n, bool mods_down,
                  int *target, double *dy, bool *started);

typedef struct {
    int state; /* 0 idle, 1 armed, 2 moving */
    struct {
        int id;
        int x;
        int y;
        bool used;
    } prev[64];
    double last_full;
    double armed_x;
    double armed_y;
} MoveGesture;

enum { MV_NONE = 0, MV_STARTED, MV_MOVED, MV_ENDED };

void move_init(MoveGesture *m);
int move_on_frame(MoveGesture *m, const Contact *c, int n, double now,
                  double *mx, double *my);

static inline double tt_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static inline void tt_sleep_ms(int ms)
{
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&req, &req) == -1 && errno == EINTR)
        ;
}

static inline double tt_clampd(double v, double lo, double hi)
{
    if (v < lo)
        return lo;
    if (v > hi)
        return hi;
    return v;
}

#endif
