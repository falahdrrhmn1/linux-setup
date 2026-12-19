/* Pure gesture logic: two-finger level swipe and five-finger window move. */
#include "touchtamer.h"

#include <math.h>
#include <string.h>

void pad_init(PadGesture *p, int x_max, int y_max)
{
    memset(p, 0, sizeof(*p));
    p->x_max = x_max;
    p->y_max = y_max;
    p->deadzone = (int)(y_max * 0.015);
    if (p->deadzone < 1)
        p->deadzone = 1;
    p->active = false;
    p->moving = false;
    p->nids = 0;
    p->target = 0;
    p->last_y = 0.0;
}

static bool same_ids(const PadGesture *p, const Contact *c, int n)
{
    if (p->nids != n)
        return false;
    for (int i = 0; i < n; i++) {
        bool found = false;
        for (int j = 0; j < p->nids; j++) {
            if (p->ids[j] == c[i].id) {
                found = true;
                break;
            }
        }
        if (!found)
            return false;
    }
    return true;
}

bool pad_on_frame(PadGesture *p, const Contact *c, int n, bool mods_down,
                  int *target, double *dy_out, bool *started)
{
    if (n != 2 || !mods_down) {
        p->active = false;
        return false;
    }

    double avg_x = (c[0].x + c[1].x) / 2.0;
    double avg_y = (c[0].y + c[1].y) / 2.0;

    if (!p->active || !same_ids(p, c, n)) {
        p->active = true;
        p->moving = false;
        p->nids = n;
        p->ids[0] = c[0].id;
        p->ids[1] = c[1].id;
        p->target = (avg_x * 2 < p->x_max) ? 1 : 2;
        p->last_y = avg_y;
        *target = p->target;
        *dy_out = 0.0;
        *started = true;
        return true;
    }

    double dy = p->last_y - avg_y;
    if (!p->moving) {
        if (fabs(dy) < p->deadzone)
            return false;
        p->moving = true;
    }
    p->last_y = avg_y;
    if (dy == 0.0)
        return false;

    *target = p->target;
    *dy_out = dy;
    *started = false;
    return true;
}

void move_init(MoveGesture *m)
{
    memset(m, 0, sizeof(*m));
    m->state = 0;
}

static int find_prev(const MoveGesture *m, int id)
{
    for (int i = 0; i < 64; i++) {
        if (m->prev[i].used && m->prev[i].id == id)
            return i;
    }
    return -1;
}

int move_on_frame(MoveGesture *m, const Contact *c, int n, double now,
                  double *mx_out, double *my_out)
{
    static const int FINGERS = 5;
    static const int KEEP_FINGERS = 4;
    static const double GRACE = 0.2;
    static const double DEADZONE_SQ = 1600.0;

    double sum_x = 0.0;
    double sum_y = 0.0;
    int matched = 0;

    for (int i = 0; i < n; i++) {
        int idx = find_prev(m, c[i].id);
        if (idx >= 0) {
            sum_x += c[i].x - m->prev[idx].x;
            sum_y += c[i].y - m->prev[idx].y;
            matched++;
        }
    }

    memset(m->prev, 0, sizeof(m->prev));
    int count = n < 64 ? n : 64;
    for (int i = 0; i < count; i++) {
        m->prev[i].used = true;
        m->prev[i].id = c[i].id;
        m->prev[i].x = c[i].x;
        m->prev[i].y = c[i].y;
    }

    double mx = matched ? sum_x / matched : 0.0;
    double my = matched ? sum_y / matched : 0.0;
    int tips = n;

    if (tips == FINGERS)
        m->last_full = now;

    if (m->state == 0) {
        if (tips == FINGERS) {
            m->state = 1;
            m->armed_x = 0.0;
            m->armed_y = 0.0;
        }
        return MV_NONE;
    }

    if (m->state == 1) {
        if (tips != FINGERS) {
            m->state = 0;
            return MV_NONE;
        }
        m->armed_x += mx;
        m->armed_y += my;
        if (m->armed_x * m->armed_x + m->armed_y * m->armed_y < DEADZONE_SQ)
            return MV_NONE;
        m->state = 2;
        *mx_out = m->armed_x;
        *my_out = m->armed_y;
        return MV_STARTED;
    }

    if (m->state == 2) {
        if (tips == 0 || (tips < FINGERS && now - m->last_full > GRACE)) {
            m->state = 0;
            return MV_ENDED;
        }
        if (tips < KEEP_FINGERS || (mx == 0.0 && my == 0.0))
            return MV_NONE;
        *mx_out = mx;
        *my_out = my;
        return MV_MOVED;
    }

    return MV_NONE;
}
