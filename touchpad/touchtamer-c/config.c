/* Config parsing, logging and small path helpers. */
#include "touchtamer.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>

static const char *home_dir(void)
{
    const char *h = getenv("HOME");
    return (h && h[0]) ? h : ".";
}

void config_defaults(Config *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->level_gesture = 1;
    snprintf(cfg->gesture_mod, sizeof(cfg->gesture_mod), "%s", "ctrl+shift");
    cfg->full_height_pct = 60;
    cfg->move_gesture = 1;
    cfg->move_speed_pct = 150;
    cfg->size_hotkeys = 1;
    cfg->width_hotkeys = 1;
    cfg->hide_after_ms = 1800;   /* long enough to reach the slider */
    cfg->alpha = 245;
    cfg->suppress_scroll = 1;
    cfg->numpad = 1;
    cfg->debug = 0;
}

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    if (!*s)
        return s;
    char *e = s + strlen(s) - 1;
    while (e > s && isspace((unsigned char)*e))
        *e-- = '\0';
    return s;
}

static void set_int(int *dst, const char *raw)
{
    char *end = NULL;
    errno = 0;
    long v = strtol(raw, &end, 10);
    if (errno == ERANGE)
        return;
    if (end == raw || *end != '\0')
        return;
    *dst = (int)v;
}

void config_load(Config *cfg, const char *path)
{
    char line[1024];
    bool in_section = false;

    if (!path || !path[0])
        return;
    FILE *fh = fopen(path, "r");
    if (!fh)
        return;

    while (fgets(line, sizeof(line), fh)) {
        char *s = trim(line);
        if (!*s || *s == ';' || *s == '#')
            continue;
        if (*s == '[') {
            char *close = strchr(s, ']');
            if (!close)
                continue;
            *close = '\0';
            char *sec = trim(s + 1);
            in_section = (strcasecmp(sec, "touchtamer") == 0);
            continue;
        }
        if (!in_section)
            continue;

        char *eq = strchr(s, '=');
        char *colon = strchr(s, ':');
        char *delim = NULL;
        if (eq && colon)
            delim = (eq < colon) ? eq : colon;
        else if (eq)
            delim = eq;
        else if (colon)
            delim = colon;
        if (!delim)
            continue;
        *delim = '\0';
        char *key = trim(s);
        char *val = trim(delim + 1);

        if (strcasecmp(key, "gesture_mod") == 0) {
            size_t i;
            for (i = 0; val[i] && i + 1 < sizeof(cfg->gesture_mod); i++)
                cfg->gesture_mod[i] = (char)tolower((unsigned char)val[i]);
            cfg->gesture_mod[i] = '\0';
        } else if (strcasecmp(key, "level_gesture") == 0) {
            set_int(&cfg->level_gesture, val);
        } else if (strcasecmp(key, "full_height_pct") == 0) {
            set_int(&cfg->full_height_pct, val);
        } else if (strcasecmp(key, "move_gesture") == 0) {
            set_int(&cfg->move_gesture, val);
        } else if (strcasecmp(key, "move_speed_pct") == 0) {
            set_int(&cfg->move_speed_pct, val);
        } else if (strcasecmp(key, "size_hotkeys") == 0) {
            set_int(&cfg->size_hotkeys, val);
        } else if (strcasecmp(key, "width_hotkeys") == 0) {
            set_int(&cfg->width_hotkeys, val);
        } else if (strcasecmp(key, "hide_after_ms") == 0) {
            set_int(&cfg->hide_after_ms, val);
        } else if (strcasecmp(key, "alpha") == 0) {
            set_int(&cfg->alpha, val);
        } else if (strcasecmp(key, "suppress_scroll") == 0) {
            set_int(&cfg->suppress_scroll, val);
        } else if (strcasecmp(key, "numpad") == 0) {
            set_int(&cfg->numpad, val);
        } else if (strcasecmp(key, "debug") == 0) {
            set_int(&cfg->debug, val);
        }
    }
    fclose(fh);

    if (cfg->alpha < 40)
        cfg->alpha = 40;
    if (cfg->alpha > 255)
        cfg->alpha = 255;
    if (cfg->move_speed_pct < 10)
        cfg->move_speed_pct = 10;
    if (cfg->hide_after_ms < 100)
        cfg->hide_after_ms = 100;
}

void tt_log(const Config *cfg, const char *fmt, ...)
{
    if (!cfg || !cfg->debug)
        return;

    char dir[512];
    char path[1024];
    snprintf(dir, sizeof(dir), "%s/.cache/touchtamer", home_dir());
    mkdir(dir, 0755);
    snprintf(path, sizeof(path), "%s/TouchTamer.log", dir);

    FILE *fh = fopen(path, "a");
    if (!fh)
        return;

    char stamp[64];
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tmv);
    fprintf(fh, "%s ", stamp);

    va_list ap;
    va_start(ap, fmt);
    vfprintf(fh, fmt, ap);
    va_end(ap);
    fputc('\n', fh);
    fclose(fh);
}
