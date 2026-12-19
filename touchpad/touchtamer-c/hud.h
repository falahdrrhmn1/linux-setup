#ifndef HUD_H
#define HUD_H

#include "touchtamer.h"

/* On-screen level (volume / brightness), Xlib + cairo, same glass look as the
 * number panel. Own X connection: also watches the Fn volume/brightness keys
 * (raw events, the keys themselves keep working without us). */
typedef struct Hud Hud;

enum { HUD_BRIGHTNESS = 1, HUD_VOLUME = 2 };

/* Called when a level key goes down or up. */
typedef void (*HudKeyCallback)(int target, bool down, void *user);

/* The pointer moved the slider (pct 0..100), or clicked the speaker (pct < 0). */
typedef void (*HudSetCallback)(int target, int pct, void *user);

Hud *hud_new(const Config *cfg, HudKeyCallback cb, HudSetCallback set, void *user);
void hud_show(Hud *hud, int target, int pct, bool muted);
/* Pixels to keep free above the dock (number panel open); 0 = none. */
void hud_set_lift(Hud *hud, int px);
void hud_free(Hud *hud);

#endif
