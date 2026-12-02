// SPDX-License-Identifier: AGPL-3.0-or-later
/* An app that holds its own volume (level 10), for tests/sound/volume.script:
 * it starts at 4 (t48_sound_volume), steps it with the volume keys, logs each
 * level and shows it, as an app that keeps its own volume would. X closes it. */
#include <stdio.h>
#include "t48.h"

static void draw(int level)
{
    t48_surface *s = t48_screen();
    const t48_theme *t = t48_theme_now();
    char b[32];
    t48_ui_clear(s, t->bg);
    t48_ui_header(s, "Own volume", t48_has_touch(), 0);
    snprintf(b, sizeof b, "Volume %d", level);
    t48_text(s, 16, t48_ui_head_h() + 20, &t48_font_normal, t->text, b);
    t48_damage_all();
}

int main(void)
{
    t48_event ev;
    int level = 4;

    if (t48_app_init() < 0) return 1;
    fprintf(stderr, "ownvolume: own volume: %s\n", t48_volume_own() ? "yes" : "no");
    t48_sound_volume(level);
    draw(level);
    while (t48_poll(&ev, -1) >= 0) {
        if (ev.type == T48_EV_QUIT) break;
        if (ev.type == T48_EV_RESUME || ev.type == T48_EV_THEME) draw(level);
        if (ev.type != T48_EV_KEY || !ev.state) continue;
        if (ev.key == T48_KEY_BACK) break;
        if (ev.key == T48_KEY_VOLUP || ev.key == T48_KEY_VOLDOWN) {
            level += ev.key == T48_KEY_VOLUP ? 1 : -1;
            if (level < 0) level = 0;
            if (level > T48_VOLUME_MAX) level = T48_VOLUME_MAX;
            t48_sound_volume(level);
            fprintf(stderr, "ownvolume: volume %d\n", level);
            draw(level);
        }
    }
    return 0;
}
