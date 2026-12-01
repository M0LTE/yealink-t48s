// SPDX-License-Identifier: AGPL-3.0-or-later
/* An app with modules (API level 9), for tests/26-modules.script: it says on
 * standard error which module folders the shell gave it in T48_MODULES, and
 * what each one's manifest calls itself, as an app that runs its modules
 * would find them. Packed into the test feeds by tests/mkfeeds.sh. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "t48.h"

static void draw(void)
{
    t48_surface *s = t48_screen();
    const t48_theme *t = t48_theme_now();
    t48_ui_clear(s, t->bg);
    t48_ui_header(s, "Module host", t48_has_touch(), T48_UI_GO);
    t48_text(s, 16, t48_ui_head_h() + 20, &t48_font_small, t->dim, "Its modules are in the shell's log. X: close");
    t48_damage_all();
}

int main(void)
{
    t48_event ev;
    if (t48_app_init() < 0) return 1;
    const char *mods = getenv(T48_ENV_MODULES);
    fprintf(stderr, "modhost: modules %s\n", mods ? mods : "(none)");
    for (char *list = mods ? strdup(mods) : NULL, *save = NULL, *d = list ? strtok_r(list, ":", &save) : NULL; d;
         d = strtok_r(NULL, ":", &save)) {
        char path[400];
        snprintf(path, sizeof path, "%s/manifest.json", d);
        FILE *f = fopen(path, "r");
        fprintf(stderr, "modhost: %s %s\n", strrchr(d, '/') ? strrchr(d, '/') + 1 : d, f ? "has a manifest" : "has no manifest");
        if (f) fclose(f);
    }
    draw();
    while (t48_poll(&ev, -1) >= 0) {
        if (ev.type == T48_EV_QUIT) break;
        if (ev.type == T48_EV_KEY && ev.state && ev.key == T48_KEY_BACK) break;
        if (ev.type == T48_EV_PAUSE) t48_paused();
        if (ev.type == T48_EV_RESUME || ev.type == T48_EV_THEME) draw();
    }
    return 0;
}
